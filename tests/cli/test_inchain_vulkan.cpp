// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_inchain_vulkan.cpp
/// @brief The hot Vulkan commands called from translated code without leaving
/// it (winapi/graphics/vulkan/vulkan_in_chain.hpp).
///
/// The class table is checked against the Khronos registry's command list
/// (command_dispatch.inc, generated from vk.xml). The program test runs a guest
/// loop on both crossings; what it must compute comes from the specification:
/// vkGetFenceStatus returns VK_SUCCESS (0) for a signaled fence and
/// VK_NOT_READY (1) for another, an update of no descriptor sets does nothing,
/// and a call preserves RBX, RSI, RDI, RBP and, on x86 (VKAPI_CALL is
/// __stdcall), pops its arguments.

#include <gtest/gtest.h>

#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/metal/metal_device.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/thunk_inchain.hpp"
#include "winapi/core/host_in_chain.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/vulkan_in_chain.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::cli;
using vitreo::cpu::jit::JitCompiler;
using vitreo::winapi::InChainClass;
using vitreo::winapi::VulkanManager;
namespace vk = vitreo::winapi::vulkan_instance_layout;

namespace {

/// Every command of the Khronos registry and the type of its first parameter.
const std::map<std::string_view, std::string_view>& registry_commands() {
    static const std::map<std::string_view, std::string_view> commands{
#define VULKAN_COMMAND(name, kind) {#name, #kind},
#include "winapi/graphics/vulkan/command_dispatch.inc"
#undef VULKAN_COMMAND
    };
    return commands;
}

}  // namespace

// A recorded command is class A; creating or destroying an object, which takes
// VkAllocationCallbacks, never is; and the exports and the entries a layer
// chain ends at agree.
TEST(VulkanInChainClassTest, ExportsCarryTheClassOfTheirCommand) {
    VulkanManager manager;
    const winapi::DllExports exports = winapi::vulkan::create_vulkan_thunks(manager);
    std::map<std::string, InChainClass> classes;
    for (const auto& entry : exports.entries) classes[entry.name] = entry.in_chain;
    usize recorded = 0, in_chain = 0;
    for (const auto& [name, kind] : registry_commands()) {
        const auto exported = classes.find(std::string(name));
        if (exported == classes.end()) continue;
        const auto terminator = classes.find(std::string(VulkanManager::kTerminatorPrefix) + std::string(name));
        ASSERT_NE(terminator, classes.end()) << name;
        EXPECT_EQ(exported->second, terminator->second) << name;
        EXPECT_EQ(exported->second, winapi::vulkan::command_in_chain_class(name)) << name;
        in_chain += exported->second == InChainClass::A;
        if (name.starts_with("vkCmd")) {
            ++recorded;
            EXPECT_EQ(kind, "CommandBuffer") << name;
            EXPECT_EQ(exported->second, InChainClass::A) << name;
        }
        if (name.starts_with("vkCreate") || name.starts_with("vkDestroy") || name == "vkAllocateMemory" ||
            name == "vkFreeMemory") {
            EXPECT_EQ(exported->second, InChainClass::None) << name;
        }
    }
    EXPECT_GT(recorded, 40u);
    EXPECT_GT(in_chain, recorded);
    // Only commands: the loader's own entries keep the full path.
    for (const auto& [name, cls] : classes) {
        if (name.starts_with(VulkanManager::kLoaderPrefix)) EXPECT_EQ(cls, InChainClass::None) << name;
    }
    for (const char* name : {"vkUpdateDescriptorSets", "vkAllocateDescriptorSets", "vkBeginCommandBuffer",
                             "vkGetFenceStatus", "vkUpdateDescriptorSetWithTemplate", "vkCmdDrawIndexed"}) {
        EXPECT_EQ(classes.at(name), InChainClass::A) << name;
    }
    for (const char* name : {"vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkQueueSubmit", "vkQueuePresentKHR"}) {
        EXPECT_EQ(classes.at(name), InChainClass::None) << name;
    }
}

// Brief: what records into a command buffer or fills descriptor sets, in the
// export and in the entry a layer chain ends at, which is the one a program
// under a layer calls. Not what waits, submits or signals.
TEST(VulkanInChainClassTest, RecordingCommandsAreBrief) {
    VulkanManager manager;
    std::map<std::string, bool> brief;
    for (const auto& entry : winapi::vulkan::create_vulkan_thunks(manager).entries) brief[entry.name] = entry.brief;
    usize commands = 0;
    for (const auto& [name, kind] : registry_commands()) {
        const auto exported = brief.find(std::string(name));
        if (exported == brief.end()) continue;
        EXPECT_EQ(exported->second, brief.at(std::string(VulkanManager::kTerminatorPrefix) + std::string(name))) << name;
        if (name.starts_with("vkCmd")) EXPECT_TRUE(exported->second) << name;
        commands += exported->second;
    }
    EXPECT_GT(commands, 40u);
    for (const char* name : {"vkBeginCommandBuffer", "vkEndCommandBuffer", "vkUpdateDescriptorSets",
                             "vkAllocateDescriptorSets", "vkResetDescriptorPool"}) {
        EXPECT_TRUE(brief.at(name)) << name;
    }
    for (const char* name : {"vkQueueSubmit", "vkQueuePresentKHR", "vkWaitForFences", "vkGetFenceStatus", "vkSetEvent",
                             "vkSignalSemaphore", "vkGetQueryPoolResults", "vkResetCommandPool", "vkCreateBuffer",
                             "vkFlushMappedMemoryRanges", "vkAcquireNextImageKHR"}) {
        EXPECT_FALSE(brief.at(name)) << name;
    }
}

namespace {

constexpr GuestAddr kBase = 0x60000, kCode = 0x61000, kIat = 0x63000, kTeb = 0x64000, kData = 0x66000;
constexpr usize kBytes = 0x20000;
constexpr GuestAddr kStack = kBase + kBytes - 0x1000;
constexpr GuestAddr kThunks = 0x70000000;
enum Import : u32 { kFenceStatus, kUpdateSets, kLineWidth, kImports };

struct Outcome {
    RunResult result;
    cpu::CpuState cpu;
    u64 served{0};
    double nanoseconds{0};  ///< per call, the loop's own instructions included
};

class InChainVulkanTest : public ::testing::Test {
protected:
    void SetUp() override {
        winapi::host_in_chain::force_for_test(winapi::host_in_chain::Force::On);
        set_in_chain_crossing_counting(true);
        if (const char* off = in_chain_full_path_diagnostic()) {
            GTEST_SKIP() << "in-chain crossings off in this process: " << off;
        }
        if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    }
    void TearDown() override {
        winapi::host_in_chain::force_for_test(winapi::host_in_chain::Force::None);
        set_in_chain_crossing_counting(false);
        JitCompiler::set_inchain_thunks_codegen_for_test(-1);
        JitCompiler::set_jit_hot_threshold_for_test(0);
    }

    struct Code {
        std::vector<u8> bytes;
        void raw(std::initializer_list<u8> b) { bytes.insert(bytes.end(), b); }
        void u32le(u64 v) {
            for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<u8>(v >> (8 * i)));
        }
        void rel32(GuestAddr target) { u32le(target - (kCode + bytes.size() + 4)); }
        void call(bool is64, Import i) {
            raw({0xFF, 0x15});  // call [rip+disp32] / call [disp32]
            if (is64) rel32(kIat + i * 8);
            else u32le(kIat + i * 4);
        }
    };

    /// for (ebx = loops; ebx; --ebx) {
    ///     esi += vkGetFenceStatus(device, signaled);
    ///     edi += vkGetFenceStatus(device, unsignaled);
    ///     vkUpdateDescriptorSets(device, 0, NULL, 0, NULL);
    ///     vkCmdSetLineWidth(NULL, 1.0f);          // no such command buffer
    /// }
    /// Without the first three calls when @p recording_only.
    static Code program(bool is64, u32 loops, u32 device, const u32 (&fences)[2], bool recording_only) {
        Code c;
        c.raw({0xBB}); c.u32le(loops);              // mov ebx, loops
        c.raw({0x31, 0xF6, 0x31, 0xFF});            // xor esi, esi; xor edi, edi
        if (is64) c.raw({0x48, 0x83, 0xEC, 0x38});  // sub rsp, 0x38
        const GuestAddr loop = kCode + c.bytes.size();
        for (u32 i = 0; i < 2 && !recording_only; ++i) {
            if (is64) {
                c.raw({0xB9}); c.u32le(device);     // mov ecx, device
                c.raw({0xBA}); c.u32le(fences[i]);  // mov edx, fence
            } else {
                c.raw({0x6A, 0x00, 0x68}); c.u32le(fences[i]);  // push 0; push fence (64 bits)
                c.raw({0x68}); c.u32le(device);     // push device
            }
            c.call(is64, kFenceStatus);
            c.raw({0x01, static_cast<u8>(i == 0 ? 0xC6 : 0xC7)});  // add esi / edi, eax
        }
        if (recording_only) {
        } else if (is64) {
            c.raw({0xB9}); c.u32le(device);
            c.raw({0x31, 0xD2, 0x45, 0x31, 0xC0, 0x45, 0x31, 0xC9});              // edx = r8d = r9d = 0
            c.raw({0x48, 0xC7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x00, 0x00});        // [rsp+0x20] = 0
        } else {
            for (int i = 0; i < 4; ++i) c.raw({0x6A, 0x00});
            c.raw({0x68}); c.u32le(device);
        }
        if (!recording_only) c.call(is64, kUpdateSets);
        if (is64) c.raw({0x31, 0xC9});              // xor ecx, ecx
        else c.raw({0x68, 0x00, 0x00, 0x80, 0x3F, 0x6A, 0x00});                   // push 1.0f; push 0
        c.call(is64, kLineWidth);
        if (is64) c.raw({0xFF, 0xCB}); else c.raw({0x4B});                        // dec ebx
        c.raw({0x0F, 0x85}); c.rel32(loop);         // jnz loop
        if (is64) c.raw({0x48, 0x83, 0xC4, 0x38});  // add rsp, 0x38
        c.raw({0xC3});
        return c;
    }

    /// A 32-bit guest's calls into @p manager, for the objects the loop uses.
    static u32 make(VulkanManager& manager, GuestMemory& memory, cpu::CpuState& cpu,
                    void (VulkanManager::*command)(winapi::Marshaler&), std::initializer_list<u32> args) {
        winapi::Marshaler m(memory);
        m.attach_cpu(cpu);
        GuestAddr at = static_cast<GuestAddr>(cpu.sp()) + 4;
        for (const u32 arg : args) {
            EXPECT_TRUE(memory.write_u32(at, arg).is_ok());
            at += 4;
        }
        (manager.*command)(m);
        return static_cast<u32>(cpu.gpr.rax);
    }
    /// Creates a device and a signaled and an unsignaled fence.
    static void objects(VulkanManager& manager, GuestMemory& memory, u32& device, u32 (&fences)[2]) {
        cpu::CpuState cpu;
        cpu.init_protected_mode();
        cpu.set_sp(kStack - 0x800);
        constexpr u32 info = kData, out = kData + 0x100, count = kData + 0x110;
        const auto zero = [&] { ASSERT_TRUE(memory.write_bytes(info, std::vector<u8>(0x100).data(), 0x100).is_ok()); };
        zero();
        ASSERT_TRUE(memory.write_u32(info, vk::InstanceCreateInfo_type).is_ok());
        ASSERT_EQ(make(manager, memory, cpu, &VulkanManager::impl_vkCreateInstance, {info, 0, out}), 0u);
        const u32 instance = memory.read_u32(out).value();
        ASSERT_TRUE(memory.write_u32(count, 1).is_ok());
        ASSERT_EQ(make(manager, memory, cpu, &VulkanManager::impl_vkEnumeratePhysicalDevices, {instance, count, out}), 0u);
        const u32 physical = memory.read_u32(out).value();
        zero();
        ASSERT_TRUE(memory.write_u32(info, vk::DeviceCreateInfo_type).is_ok());
        ASSERT_EQ(make(manager, memory, cpu, &VulkanManager::impl_vkCreateDevice, {physical, info, 0, out}), 0u);
        device = memory.read_u32(out).value();
        for (u32 i = 0; i < 2; ++i) {
            zero();
            ASSERT_TRUE(memory.write_u32(info, 8).is_ok());                // VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
            ASSERT_TRUE(memory.write_u32(info + 8, i == 0 ? 1 : 0).is_ok());  // VK_FENCE_CREATE_SIGNALED_BIT
            ASSERT_EQ(make(manager, memory, cpu, &VulkanManager::impl_vkCreateFence, {device, info, 0, out}), 0u);
            ASSERT_EQ(memory.read_u32(out + 4).value(), 0u) << "the loop passes 32 bits of the handle";
            fences[i] = memory.read_u32(out).value();
        }
    }

    static Outcome run(bool is64, bool in_chain, u32 loops, bool recording_only = false) {
        JitCompiler::set_inchain_thunks_codegen_for_test(in_chain ? 1 : 0);
        JitCompiler::set_jit_hot_threshold_for_test(1);
        Outcome out;
        GuestMemory memory;
        EXPECT_TRUE(memory.map_region(kBase, kBytes, MemoryProtection::ReadWrite).is_ok());
        VulkanManager manager;
        manager.set_memory(&memory);
        manager.set_backend(::vitreo::graphics::MetalDevice::instance());
        u32 device = 0, fences[2]{};
        objects(manager, memory, device, fences);
        if (::testing::Test::HasFatalFailure()) return out;

        winapi::ThunkRegistry registry{kThunks};
        EXPECT_TRUE(registry.register_dll("vulkan-1.dll", winapi::vulkan::create_vulkan_thunks(manager)).is_ok());
        const usize slab = (registry.thunk_end() - registry.thunk_base() + 0xFFF) & ~usize{0xFFF};
        EXPECT_TRUE(memory.map_region(registry.thunk_base(), slab, MemoryProtection::ReadWrite).is_ok());
        std::vector<u8> stubs(slab, 0);
        for (usize slot = 0; slot < slab; slot += 16) {
            std::fill_n(stubs.begin() + static_cast<std::ptrdiff_t>(slot), winapi::ThunkRegistry::STUB_SIZE, u8{0x90});
        }
        EXPECT_TRUE(memory.write_bytes(registry.thunk_base(), stubs.data(), stubs.size()).is_ok());
        const char* const names[kImports] = {"vkGetFenceStatus", "vkUpdateDescriptorSets", "vkCmdSetLineWidth"};
        for (u32 i = 0; i < kImports; ++i) {
            const GuestAddr stub = registry.get_thunk_address("vulkan-1.dll", names[i]).value();
            EXPECT_TRUE((is64 ? memory.write_u64(kIat + i * 8, stub) : memory.write_u32(kIat + i * 4, static_cast<u32>(stub)))
                            .is_ok());
        }
        const Code code = program(is64, loops, device, fences, recording_only);
        EXPECT_TRUE(memory.write_bytes(kCode, code.bytes.data(), code.bytes.size()).is_ok());
        cpu::CpuState& cpu = out.cpu;
        if (is64) {
            cpu.init_long_mode();
            cpu.seg.gs_desc.base = kTeb;
            cpu.set_sp(kStack + 8);  // RSP is 8 mod 16 at a function's entry
            EXPECT_TRUE(memory.write_u64(cpu.sp(), PROCESS_RETURN_SENTINEL).is_ok());
        } else {
            cpu.init_protected_mode();
            cpu.seg.fs_desc.base = kTeb;
            cpu.set_sp(kStack);
            EXPECT_TRUE(memory.write_u32(cpu.sp(), static_cast<u32>(PROCESS_RETURN_SENTINEL)).is_ok());
        }
        cpu.gpr.rbp = 0x1234;
        cpu.rip = kCode;
        winapi::ProcessManager process;
        RunConfig config;
        config.max_instructions = u64{loops} * 64 + 1000;
        const u64 served = in_chain_host_crossings_this_thread();
        const auto start = std::chrono::steady_clock::now();
        out.result = run_execution_loop(cpu, memory, registry, process, config);
        const std::chrono::duration<double, std::nano> took = std::chrono::steady_clock::now() - start;
        out.nanoseconds = took.count() / (4.0 * loops);
        out.served = in_chain_host_crossings_this_thread() - served;
        return out;
    }
};

}  // namespace

TEST_F(InChainVulkanTest, HotCommandsGiveTheSameResultsWithoutLeavingTheChain) {
    constexpr u32 kLoops = 60;
    for (const bool is64 : {true, false}) {
        for (const bool in_chain : {true, false}) {
            SCOPED_TRACE(std::string(is64 ? "x64" : "x86") + (in_chain ? ", in chain" : ", dispatcher"));
            const Outcome o = run(is64, in_chain, kLoops);
            ASSERT_TRUE(o.result.success) << o.result.error_message;
            EXPECT_EQ(o.cpu.gpr.get32(6), 0u) << "VK_SUCCESS: the signaled fence";
            EXPECT_EQ(o.cpu.gpr.get32(7), kLoops) << "VK_NOT_READY: the other";
            EXPECT_EQ(o.cpu.gpr.get32(3), 0u);
            EXPECT_EQ(o.cpu.gpr.get32(5), 0x1234u);
            EXPECT_EQ(o.cpu.sp(), is64 ? kStack + 16 : kStack + 4);
            // All four calls of a pass, once the loop is compiled.
            if (in_chain) EXPECT_GE(o.served, 4u * (kLoops - 4));
            else EXPECT_EQ(o.served, 0u);
        }
    }
}

// Learn, SuspendThread: the thread stops running code of the application. A
// thread that does nothing but record commands stops too, behind the command
// it is in, and goes on when it is resumed.
TEST_F(InChainVulkanTest, AThreadThatOnlyRecordsIsSuspendedAndResumed) {
    auto& registry = winapi::ThreadSuspendRegistry::instance();
    const u32 tid = winapi::ThreadManager::get_current_thread_id_static();
    for (const bool is64 : {true, false}) {
        SCOPED_TRACE(is64 ? "x64" : "x86");
        std::atomic<bool> done{false};
        u32 stops = 0, moved = 0;
        std::thread peer([&] {
            const auto loops_left = [&](bool& parked) -> u64 {
                for (const auto& sample : registry.sample_threads()) {
                    if (sample.tid != tid) continue;
                    parked = sample.parked;
                    return sample.ebx;
                }
                parked = false;
                return 0;
            };
            u64 last = ~u64{0};
            while (!done.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                if (!registry.request_suspend(tid)) continue;
                // Only a stopped thread's registers are up to date in memory.
                bool parked = false;
                const u64 left = loops_left(parked);
                if (parked && left != 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    bool still = false;
                    EXPECT_EQ(loops_left(still), left);
                    EXPECT_TRUE(still);
                    ++stops;
                    moved += left < last;
                    last = left;
                }
                registry.request_resume(tid);
            }
        });
        const Outcome o = run(is64, true, 4'000'000, /*recording_only=*/true);
        done.store(true);
        peer.join();
        ASSERT_TRUE(o.result.success) << o.result.error_message;
        EXPECT_EQ(o.cpu.gpr.get32(3), 0u);
        EXPECT_GT(o.served, 3'900'000u);
        EXPECT_GT(stops, 3u);
        EXPECT_GT(moved, 3u);
    }
}

// The cost of a call that does next to nothing, on either crossing:
//   VITREO_VULKAN_CROSSING_BENCH=1 vitreo_integration_tests --gtest_filter=InChainVulkanTest.CrossingCost
TEST_F(InChainVulkanTest, CrossingCost) {
    if (std::getenv("VITREO_VULKAN_CROSSING_BENCH") == nullptr) GTEST_SKIP() << "a measurement";
    set_in_chain_crossing_counting(false);
    for (u32 round = 0; round < 3; ++round) {
        for (const bool is64 : {true, false}) {
            const Outcome in = run(is64, true, 1'000'000), full = run(is64, false, 1'000'000);
            ASSERT_TRUE(in.result.success && full.result.success);
            std::printf("[ vulkan  ] %s call: %.1f ns in chain, %.1f ns through the dispatcher\n", is64 ? "x64" : "x86",
                        in.nanoseconds, full.nanoseconds);
        }
    }
}
