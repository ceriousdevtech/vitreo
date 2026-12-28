// SPDX-License-Identifier: LGPL-2.1-only
//
// Compiled Metal libraries kept on disk (TranslationCache::metal_libraries):
// a program that starts again reads back what it compiled before instead of
// compiling it, whatever room Metal's own cache has left. A damaged entry, one
// Metal refuses, or one without the wanted function is compiled again.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include "graphics/shaders/translation_cache.hpp"

#include <objc/runtime.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

extern "C" id objc_initWeak(id* location, id object);
extern "C" id objc_loadWeakRetained(id* location);
extern "C" void objc_destroyWeak(id* location);
extern "C" void objc_release(id object);

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

namespace fs = std::filesystem;
namespace profile = compile_profile;

class LibraryStoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        root = fs::temp_directory_path() / ("vitreo-library-store-" + std::to_string(::getpid()));
        fs::remove_all(root);
        TranslationCache::metal_libraries().reset_for_test(root.string());
    }
    void TearDown() override {
        TranslationCache::metal_libraries().reset_for_test("");
        if (!root.empty()) fs::remove_all(root);
    }

    static BackendComputePipelineDesc kernel(u32 value) {
        static const u64 salt = profile::now_ns();
        BackendComputePipelineDesc desc{};
        desc.compute_shader_msl =
            "#include <metal_stdlib>\nusing namespace metal;\n// " + std::to_string(salt) +
            "\nkernel void main0(device uint* words [[buffer(2)]]) { words[0] = " +
            std::to_string(value) + "; }\n";
        desc.compute_entry_point = "main0";
        desc.cache_key = salt + value;
        return desc;
    }

    /// What the kernel, built as a new process would build it, writes.
    static u32 run(const BackendComputePipelineDesc& desc) {
        forget_compiled_pipelines_for_test();
        auto& device = MetalDevice::instance();
        auto made = device.create_compute_pipeline(desc);
        if (!made || !made->valid()) return 0;
        const std::vector<u32> zero(4, 0u);
        BackendBufferDesc bd{};
        bd.byte_width = 16;
        bd.unordered_access = true;
        auto words = device.create_buffer(bd, zero.data());
        BackendHeapDesc hd{};
        hd.size = 16;
        hd.cpu_visible = hd.buffers_only = true;
        auto download = device.create_heap(hd);
        if (!words || !download || download->host_pointer() == nullptr) return 0;
        BackendDispatchCall call{};
        call.pipeline = made.get();
        call.group_count_x = call.group_count_y = call.group_count_z = 1;
        call.buffers[2] = words.get();
        if (!device.dispatch(call) ||
            !device.copy_buffer_region(download->buffer(), 0, words.get(), 0, 16) ||
            !device.wait_idle()) {
            return 0;
        }
        return *static_cast<const u32*>(download->host_pointer());
    }

    static u64 compiles() { return profile::snapshot().count[profile::MetalLibrary]; }

    std::vector<fs::path> entries() const {
        TranslationCache::metal_libraries().flush();
        std::vector<fs::path> out;
        for (const auto& e : fs::recursive_directory_iterator(root)) {
            if (e.is_regular_file()) out.push_back(e.path());
        }
        return out;
    }

    fs::path root;
};

TEST_F(LibraryStoreTest, ASecondStartCompilesNothing) {
    const u64 before = compiles();
    ASSERT_EQ(run(kernel(7)), 7u);
    ASSERT_EQ(compiles(), before + 1);
    ASSERT_EQ(entries().size(), 1u);
    EXPECT_EQ(run(kernel(7)), 7u);
    EXPECT_EQ(compiles(), before + 1);
    // Another text is another library.
    EXPECT_EQ(run(kernel(8)), 8u);
    EXPECT_EQ(compiles(), before + 2);
}

/// Watches the copies Metal makes of libraries' bytes while it lives.
class LibraryCopies {
public:
    LibraryCopies() {
        s_made = 0;
        Class const library = objc_getClass("_MTLLibrary");
        if (library != nullptr) m_method = class_getInstanceMethod(library, sel_registerName("libraryDataContents"));
        if (m_method == nullptr) return;
        s_original = reinterpret_cast<id (*)(id, SEL)>(method_getImplementation(m_method));
        (void)method_setImplementation(m_method, reinterpret_cast<IMP>(&contents));
    }
    ~LibraryCopies() {
        if (m_method == nullptr) return;
        (void)method_setImplementation(m_method, reinterpret_cast<IMP>(s_original));
        for (usize i = 0; i < made(); ++i) objc_destroyWeak(&s_copies[i]);
    }
    LibraryCopies(const LibraryCopies&) = delete;
    LibraryCopies& operator=(const LibraryCopies&) = delete;
    [[nodiscard]] bool watching() const { return m_method != nullptr; }
    [[nodiscard]] usize made() const { return std::min(s_made.load(), s_copies.size()); }
    [[nodiscard]] usize alive() const {
        usize count = 0;
        for (usize i = 0; i < made(); ++i) {
            if (id const copy = objc_loadWeakRetained(&s_copies[i])) {
                ++count;
                objc_release(copy);
            }
        }
        return count;
    }

private:
    static id contents(id self, SEL name) {
        id const copy = s_original(self, name);
        const usize at = s_made.fetch_add(1);
        if (at < s_copies.size()) (void)objc_initWeak(&s_copies[at], copy);
        return copy;
    }
    static inline id (*s_original)(id, SEL){nullptr};
    static inline std::atomic<usize> s_made{0};
    static inline std::array<id, 64> s_copies{};
    Method m_method{nullptr};
};

// Metal copies a library's bytes for whoever asks for them and hands the copy
// over: storing thousands of libraries must not keep thousands of copies.
TEST_F(LibraryStoreTest, StoringALibraryLeavesNoCopyInMemory) {
    constexpr u32 kKernels = 12;
    const LibraryCopies copies;
    if (!copies.watching()) GTEST_SKIP() << "this Metal does not give a library's bytes";
    for (u32 k = 0; k < kKernels; ++k) ASSERT_EQ(run(kernel(100 + k)), 100u + k);
    ASSERT_EQ(entries().size(), kKernels);
    EXPECT_GE(copies.made(), kKernels);
    EXPECT_LE(copies.alive(), 2u);
}

TEST_F(LibraryStoreTest, ADeferredRenderPipelineReadsItsStagesBack) {
    const std::string salt = "// " + std::to_string(profile::now_ns()) + "\n";
    BackendPipelineDesc desc{};
    desc.vertex_shader_msl = "#include <metal_stdlib>\nusing namespace metal;\n" + salt +
                             "vertex float4 main0(uint i [[vertex_id]]) { return float4(i); }\n";
    desc.fragment_shader_msl = "#include <metal_stdlib>\nusing namespace metal;\n" + salt +
                               "fragment float4 main0() { return float4(0.5); }\n";
    desc.vertex_entry_point = desc.fragment_entry_point = "main0";
    desc.color_format = PixelFormat::BGRA8Unorm;
    desc.cache_key = profile::now_ns();
    desc.preserve_invariance = true;
    const auto build = [&] {
        forget_compiled_pipelines_for_test();
        auto made = MetalDevice::instance().create_pipeline(desc);
        return made && made->valid();
    };
    const u64 before = compiles();
    ASSERT_TRUE(build());
    ASSERT_EQ(compiles(), before + 2);
    // Stored by the compiler's completion thread, after the pipeline may
    // already be formed.
    for (int i = 0; i < 200 && entries().size() < 2; ++i) ::usleep(10'000);
    ASSERT_EQ(entries().size(), 2u);
    ASSERT_TRUE(build());
    EXPECT_EQ(compiles(), before + 2);
}

TEST_F(LibraryStoreTest, AnEntryMetalCannotUseIsCompiledAgain) {
    ASSERT_EQ(run(kernel(9)), 9u);
    ASSERT_EQ(entries().size(), 1u);
    const u64 before = compiles();
    // Cut short: the checksum refuses it.
    fs::resize_file(entries()[0], fs::file_size(entries()[0]) - 5);
    EXPECT_EQ(run(kernel(9)), 9u);
    EXPECT_EQ(compiles(), before + 1);
    // Whole, but no library: Metal refuses it, and the next start finds the
    // one compiled in its place. The entry's name is its key.
    ASSERT_EQ(entries().size(), 1u);
    const std::string name = entries()[0].stem().string();
    std::array<u8, 32> key{};
    for (usize i = 0; i < key.size(); ++i) {
        key[i] = static_cast<u8>(std::stoul(name.substr(i * 2, 2), nullptr, 16));
    }
    TranslationCache::metal_libraries().store(key, std::vector<u8>(4096, 0x5Au));
    EXPECT_EQ(run(kernel(9)), 9u);
    EXPECT_EQ(compiles(), before + 2);
    EXPECT_EQ(run(kernel(9)), 9u);
    EXPECT_EQ(compiles(), before + 2);
}

TEST_F(LibraryStoreTest, WithoutADirectoryEveryStartCompiles) {
    TranslationCache::metal_libraries().reset_for_test("");
    const u64 before = compiles();
    ASSERT_EQ(run(kernel(10)), 10u);
    ASSERT_EQ(run(kernel(10)), 10u);
    EXPECT_EQ(compiles(), before + 2);
}

}  // namespace
