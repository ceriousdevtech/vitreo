// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3d12_metal.cpp
/// @brief d3d12.dll against a real GPU: command lists recorded through the
/// guest vtables, executed on Metal, read back through READBACK heaps.
///
/// Kept out of vitreo_winapi_tests because that target deliberately does not
/// link the Metal backend. The shaders are the probes' own fxc output
/// (tools/oracle_probe/d3d12_shaders), and every expected value is WARP's
/// (tools/oracle_probe/d3d12_a0*_probe.expected) or follows from the D3D
/// conversion rules cited next to it.

#include "winapi/graphics/d3d12/d3d12.hpp"
#include "winapi/graphics/d3d12/d3d12_sampler_record_cache.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_root_signature.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "winapi/graphics/common/d3d_sampler.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include "graphics/shaders/sampler_features.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/common/gpu_busy.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/dxbc_to_spirv_sm4.hpp"
#include "graphics/shaders/dxbc_vitreo_ext.hpp"
#include "d3d12_sm5_tokens.hpp"

#include "../../oracle_data/d3d12_shaders/d3d12_shaders.h"
#include "../../oracle_data/d3d12_shaders/d3d12_dual_source_shaders.h"
#include "../../oracle_data/d3d12_binding/d3d12_binding_big.h"
#include "../../oracle_data/d3d12_binding/d3d12_binding_copied_texture_srv.h"
#include "../../oracle_data/d3d12_binding/d3d12_binding_copied_view_metadata.h"
#include "../../oracle_data/d3d12_binding/d3d12_binding_float_xchg_51.h"
#include "../../oracle_data/d3d12_binding/d3d12_binding_literal_heap.h"
#include "../../oracle_data/d3d12_binding/d3d12_binding_typed_input.h"
#include "../../oracle_data/d3d12_binding/d3d12_binding_typed_uav.h"
#include "../../oracle_data/d3d12_heapwin/d3d12_heapwin_shaders.h"

namespace sysval {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#include "../../graphics/system_value_shaders.h"
#pragma clang diagnostic pop
}  // namespace sysval
namespace fl111 {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#include "../../graphics/tessellation_shaders.h"
#include "../../oracle_data/d3d11_fl111_shaders.h"
#pragma clang diagnostic pop
}  // namespace fl111

#include <gtest/gtest.h>

#include <algorithm>
#include <mutex>
#include <array>
#include <functional>
#include <cstdlib>
#include <cstdio>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <future>

namespace vitreo::winapi {
namespace {

using namespace d3d12;

constexpr GuestAddr kData = 0x40000;
constexpr usize kDataSize = 0x40000;
constexpr GuestAddr kStack = kData + kDataSize - 0x1000;
constexpr GuestAddr kIid = kData + 0x100;
constexpr GuestAddr kOut = kData + 0x200;
constexpr GuestAddr kOut2 = kData + 0x240;
constexpr GuestAddr kDesc = kData + 0x400;
constexpr GuestAddr kDesc2 = kData + 0x800;
constexpr GuestAddr kArray = kData + 0xC00;
constexpr GuestAddr kBlob = kData + 0x2000;
constexpr GuestAddr kShader = kData + 0x4000;

/// Calls through the exports and vtables, x64 or x86 (as test_d3d12.cpp).
class Harness {
public:
    explicit Harness(bool is_64bit) : m_is_64bit(is_64bit) {
        EXPECT_TRUE(memory.map_region(kData, kDataSize,
                                      MemoryProtection::ReadWrite).is_ok());
        cpu.mode = is_64bit ? cpu::CpuMode::Long : cpu::CpuMode::Protected;
        manager = std::make_unique<D3D12Manager>(
            memory, is_64bit, ::vitreo::graphics::MetalDevice::instance());
        exports = create_d3d12_thunks(*manager);
        for (const auto& entry : exports.entries) by_name[entry.name] = &entry;
        D3D12Manager::MethodThunks thunks{};
        GuestAddr next = 0x70000000;
        const auto fill = [&](const char* interface_name, auto& table) {
            for (usize slot = 0; slot < table.size(); ++slot) {
                table[slot] = next;
                by_thunk[next] = d3d12_method_export_name(interface_name, slot);
                next += 0x10;
            }
        };
        for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
            thunks.tables[table].resize(INTERFACE_TABLES[table].method_count);
            fill(INTERFACE_TABLES[table].export_name, thunks.tables[table]);
        }
        fill("Blob", thunks.blob);
        fill("RootSignatureDeserializer", thunks.root_signature_deserializer);
        fill("VersionedRootSignatureDeserializer",
             thunks.versioned_root_signature_deserializer);
        manager->set_method_thunks(thunks);
    }

    [[nodiscard]] u32 ptr_size() const { return m_is_64bit ? 8u : 4u; }
    [[nodiscard]] u64 read_ptr(GuestAddr at) const {
        return m_is_64bit ? memory.read_u64(at).value()
                          : memory.read_u32(at).value();
    }
    void write_ptr(GuestAddr at, u64 value) {
        EXPECT_TRUE((m_is_64bit ? memory.write_u64(at, value)
                                : memory.write_u32(at, static_cast<u32>(value)))
                        .is_ok());
    }
    void w32(GuestAddr at, u32 v) { EXPECT_TRUE(memory.write_u32(at, v).is_ok()); }
    void w64(GuestAddr at, u64 v) { EXPECT_TRUE(memory.write_u64(at, v).is_ok()); }
    void zero(GuestAddr at, usize bytes) {
        const std::vector<u8> z(bytes, 0);
        EXPECT_TRUE(memory.write_bytes(at, z.data(), z.size()).is_ok());
    }
    [[nodiscard]] u32 r32(GuestAddr at) const { return memory.read_u32(at).value(); }

    struct Arg {
        u64 value;
        bool wide{false};
    };
    [[nodiscard]] static Arg wide(u64 v) { return {v, true}; }

    u64 call(const std::string& name, const std::vector<Arg>& args,
             bool wide_return = false) {
        return call_on(cpu, kStack, name, args, wide_return);
    }

    /// As call(), on another guest thread's CPU state and stack.
    u64 call_on(cpu::CpuState& cpu, GuestAddr stack, const std::string& name,
                const std::vector<Arg>& args, bool wide_return = false) {
        const auto found = by_name.find(name);
        EXPECT_NE(found, by_name.end()) << name;
        if (found == by_name.end()) return ~0ull;
        cpu.gpr.rsp = stack;
        cpu.gpr.rax = 0xCCCCCCCCCCCCCCCCull;
        cpu.gpr.rdx = 0xDDDDDDDDDDDDDDDDull;
        if (m_is_64bit) {
            u64* regs[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
            for (usize i = 0; i < args.size(); ++i) {
                if (i < 4) {
                    // A float in the first four positions travels in XMMi.
                    *regs[i] = args[i].value;
                    cpu.sse.xmm[i].u64_[0] = args[i].value;
                } else {
                    EXPECT_TRUE(memory.write_u64(stack + 0x28 + (i - 4) * 8,
                                                 args[i].value).is_ok());
                }
            }
        } else {
            usize slot = 0;
            for (const Arg& a : args) {
                EXPECT_TRUE(memory.write_u32(stack + 4 + slot * 4,
                                             static_cast<u32>(a.value)).is_ok());
                ++slot;
                if (a.wide) {
                    EXPECT_TRUE(memory.write_u32(
                        stack + 4 + slot * 4,
                        static_cast<u32>(a.value >> 32)).is_ok());
                    ++slot;
                }
            }
            EXPECT_EQ(found->second->stdcall_bytes, slot * 4) << name;
        }
        Marshaler m(memory);
        m.attach_cpu(cpu);
        call_export(*found->second, m);
        if (m_is_64bit) return cpu.gpr.rax;
        // An x86 UINT64 return is EDX:EAX. GetGPUVirtualAddress is one.
        if (wide_return) {
            return (cpu.gpr.rax & 0xFFFFFFFFull) |
                   ((cpu.gpr.rdx & 0xFFFFFFFFull) << 32);
        }
        return cpu.gpr.rax & 0xFFFFFFFFull;
    }

    u64 com(GuestAddr object, usize slot, std::vector<Arg> args,
            bool wide_return = false) {
        const u64 vtable = read_ptr(object);
        const u64 thunk = read_ptr(vtable + slot * ptr_size());
        const auto name = by_thunk.find(thunk);
        EXPECT_NE(name, by_thunk.end()) << "vtable slot " << slot;
        if (name == by_thunk.end()) return ~0ull;
        args.insert(args.begin(), Arg{object});
        return call(name->second, args, wide_return);
    }

    /// As com(), on another guest thread's CPU state and stack.
    u64 com_on(cpu::CpuState& cpu, GuestAddr stack, GuestAddr object, usize slot,
               std::vector<Arg> args, bool wide_return = false) {
        const u64 vtable = read_ptr(object);
        const u64 thunk = read_ptr(vtable + slot * ptr_size());
        const auto name = by_thunk.find(thunk);
        EXPECT_NE(name, by_thunk.end()) << "vtable slot " << slot;
        if (name == by_thunk.end()) return ~0ull;
        args.insert(args.begin(), Arg{object});
        return call_on(cpu, stack, name->second, args, wide_return);
    }

    /// Learn: D3D12_GPU_VIRTUAL_ADDRESS is a UINT64 on both bitnesses.
    u64 gpu_va(GuestAddr resource) {
        return com(resource, ResourceSlot::GetGPUVirtualAddress, {}, true);
    }

    GuestAddr iid(const Guid& value) {
        EXPECT_TRUE(memory.write_bytes(kIid, reinterpret_cast<const Byte*>(&value), sizeof(value)).is_ok());
        return kIid;
    }

    /// Create through (…, riid, ppv) and return the object.
    GuestAddr made(u64 hr) {
        EXPECT_EQ(hr, S_OK);
        return read_ptr(kOut);
    }

    GuestAddr device() {
        return made(call("D3D12CreateDevice", {{0}, {D3D_FEATURE_LEVEL_11_0},
                                               {iid(IID_ID3D12DEVICE)}, {kOut}}));
    }

    GuestAddr queue(GuestAddr dev) {
        const auto& l = layout::D3D12_COMMAND_QUEUE_DESC[m_is_64bit];
        zero(kDesc, l.size);
        w32(kDesc + l.Type, D3D12_COMMAND_LIST_TYPE_DIRECT);
        return made(com(dev, DeviceSlot::CreateCommandQueue,
                        {{kDesc}, {iid(IID_ID3D12COMMANDQUEUE)}, {kOut}}));
    }

    /// A direct allocator and an open list on it.
    GuestAddr list(GuestAddr dev, GuestAddr pso = 0) {
        const GuestAddr alloc =
            made(com(dev, DeviceSlot::CreateCommandAllocator,
                     {{D3D12_COMMAND_LIST_TYPE_DIRECT},
                      {iid(IID_ID3D12COMMANDALLOCATOR)}, {kOut}}));
        return made(com(dev, DeviceSlot::CreateCommandList,
                        {{0}, {D3D12_COMMAND_LIST_TYPE_DIRECT}, {alloc}, {pso},
                         {iid(IID_ID3D12GRAPHICSCOMMANDLIST)}, {kOut}}));
    }

    /// A committed buffer or 2D texture. Sample count is 1.
    GuestAddr resource(GuestAddr dev, u32 heap_type, u32 state, u32 dimension,
                       u64 width, u32 height, u32 format, u32 flags) {
        return texture(dev, heap_type, state, dimension, width, height, format,
                       flags, 1);
    }

    /// As resource(), with an explicit sample count (a 2x depth buffer).
    GuestAddr texture(GuestAddr dev, u32 heap_type, u32 state, u32 dimension,
                      u64 width, u32 height, u32 format, u32 flags,
                      u32 samples) {
        const auto& hp = layout::D3D12_HEAP_PROPERTIES[m_is_64bit];
        const auto& rd = layout::D3D12_RESOURCE_DESC[m_is_64bit];
        zero(kDesc, hp.size);
        zero(kDesc2, rd.size);
        w32(kDesc + hp.Type, heap_type);
        w32(kDesc2 + rd.Dimension, dimension);
        w64(kDesc2 + rd.Width, width);
        w32(kDesc2 + rd.Height, height);
        EXPECT_TRUE(memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
        EXPECT_TRUE(memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
        w32(kDesc2 + rd.Format, format);
        w32(kDesc2 + rd.SampleDesc_Count, samples);
        w32(kDesc2 + rd.Layout, dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                                     ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                                     : D3D12_TEXTURE_LAYOUT_UNKNOWN);
        w32(kDesc2 + rd.Flags, flags);
        return made(com(dev, DeviceSlot::CreateCommittedResource,
                        {{kDesc}, {0}, {kDesc2}, {state}, {0},
                         {iid(IID_ID3D12RESOURCE)}, {kOut}}));
    }

    GuestAddr buffer(GuestAddr dev, u32 heap_type, u32 state, u64 bytes,
                     u32 flags = 0) {
        return resource(dev, heap_type, state, D3D12_RESOURCE_DIMENSION_BUFFER,
                        bytes, 1, 0, flags);
    }

    /// A committed 2D texture on a CPU-visible custom heap. Upload and
    /// readback heaps hold buffers only, and WriteToSubresource refuses a
    /// texture that is not CPU-visible.
    GuestAddr cpu_texture(GuestAddr dev, u32 format, u32 width, u32 height,
                          u32 flags) {
        const auto& hp = layout::D3D12_HEAP_PROPERTIES[m_is_64bit];
        const auto& rd = layout::D3D12_RESOURCE_DESC[m_is_64bit];
        zero(kDesc, hp.size);
        zero(kDesc2, rd.size);
        w32(kDesc + hp.Type, D3D12_HEAP_TYPE_CUSTOM);
        w32(kDesc + hp.CPUPageProperty, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
        w32(kDesc + hp.MemoryPoolPreference, D3D12_MEMORY_POOL_L0);
        w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE2D);
        w64(kDesc2 + rd.Width, width);
        w32(kDesc2 + rd.Height, height);
        EXPECT_TRUE(memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
        EXPECT_TRUE(memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
        w32(kDesc2 + rd.Format, format);
        w32(kDesc2 + rd.SampleDesc_Count, 1);
        w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        w32(kDesc2 + rd.Flags, flags);
        const u64 hr = com(dev, DeviceSlot::CreateCommittedResource,
                           {{kDesc},
                            {0},
                            {kDesc2},
                            {D3D12_RESOURCE_STATE_COMMON},
                            {0},
                            {iid(IID_ID3D12RESOURCE)},
                            {kOut}});
        EXPECT_EQ(hr, S_OK);
        return hr == S_OK ? read_ptr(kOut) : 0;
    }

    GuestAddr heap(GuestAddr dev, u32 type, u32 count, bool visible) {
        const auto& l = layout::D3D12_DESCRIPTOR_HEAP_DESC[m_is_64bit];
        zero(kDesc, l.size);
        w32(kDesc + l.Type, type);
        w32(kDesc + l.NumDescriptors, count);
        w32(kDesc + l.Flags, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0u);
        return made(com(dev, DeviceSlot::CreateDescriptorHeap,
                        {{kDesc}, {iid(IID_ID3D12DESCRIPTORHEAP)}, {kOut}}));
    }
    u64 cpu_start(GuestAddr heap) {
        (void)com(heap, DescriptorHeapSlot::GetCPUDescriptorHandleForHeapStart,
                  {{kOut2}});
        return read_ptr(kOut2);
    }
    u64 gpu_start(GuestAddr heap) {
        (void)com(heap, DescriptorHeapSlot::GetGPUDescriptorHandleForHeapStart,
                  {{kOut2}});
        return memory.read_u64(kOut2).value();
    }

    void transition(GuestAddr list, GuestAddr resource, u32 before, u32 after) {
        const auto& l = layout::D3D12_RESOURCE_BARRIER[m_is_64bit];
        zero(kDesc, l.size);
        w32(kDesc + l.Type, D3D12_RESOURCE_BARRIER_TYPE_TRANSITION);
        write_ptr(kDesc + l.Transition_pResource, resource);
        w32(kDesc + l.Transition_Subresource,
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
        w32(kDesc + l.Transition_StateBefore, before);
        w32(kDesc + l.Transition_StateAfter, after);
        (void)com(list, GraphicsCommandListSlot::ResourceBarrier, {{1}, {kDesc}});
    }

    /// Close, execute, and wait for the queue to finish.
    void run(GuestAddr dev, GuestAddr queue, GuestAddr list) {
        ASSERT_EQ(com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        run_closed(dev, queue, list);
    }

    void run_closed(GuestAddr dev, GuestAddr queue, GuestAddr list) {
        write_ptr(kArray, list);
        (void)com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
        const GuestAddr fence =
            made(com(dev, DeviceSlot::CreateFence,
                     {wide(0), {0}, {iid(IID_ID3D12FENCE)}, {kOut}}));
        ASSERT_EQ(com(queue, CommandQueueSlot::Signal, {{fence}, wide(1)}), S_OK);
        // A NULL event blocks until the value is reached.
        ASSERT_EQ(com(fence, FenceSlot::SetEventOnCompletion, {wide(1), {0}}),
                  S_OK);
    }

    /// Map a READBACK buffer and copy @p bytes out.
    std::vector<u8> read_back(GuestAddr buffer, usize bytes) {
        EXPECT_EQ(com(buffer, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        const GuestAddr host = read_ptr(kOut2);
        std::vector<u8> out(bytes);
        EXPECT_TRUE(memory.read_bytes(host, out.data(), bytes).is_ok());
        (void)com(buffer, ResourceSlot::Unmap, {{0}, {0}});
        return out;
    }

    /// CopyTextureRegion of subresource 0 of @p texture into @p buffer at a
    /// 256-byte row pitch footprint.
    void copy_to_footprint(GuestAddr list, GuestAddr buffer, GuestAddr texture,
                           u32 format, u32 width, u32 height,
                           u32 subresource = 0, u32 row_pitch = 256) {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[m_is_64bit];
        zero(kDesc, l.size);
        zero(kDesc2, l.size);
        write_ptr(kDesc + l.pResource, buffer);
        w32(kDesc + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
        w64(kDesc + l.PlacedFootprint_Offset, 0);
        w32(kDesc + l.PlacedFootprint_Footprint_Format, format);
        w32(kDesc + l.PlacedFootprint_Footprint_Width, width);
        w32(kDesc + l.PlacedFootprint_Footprint_Height, height);
        w32(kDesc + l.PlacedFootprint_Footprint_Depth, 1);
        w32(kDesc + l.PlacedFootprint_Footprint_RowPitch, row_pitch);
        write_ptr(kDesc2 + l.pResource, texture);
        w32(kDesc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        w32(kDesc2 + l.SubresourceIndex, subresource);
        (void)com(list, GraphicsCommandListSlot::CopyTextureRegion,
                  {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
    }

    /// CopyTextureRegion of one subresource, whole rectangle, Dst at (0,0,0).
    void copy_subresource(GuestAddr list, GuestAddr dst, u32 dst_sub,
                          GuestAddr src, u32 src_sub) {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[m_is_64bit];
        zero(kDesc, l.size);
        zero(kDesc2, l.size);
        write_ptr(kDesc + l.pResource, dst);
        w32(kDesc + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        w32(kDesc + l.SubresourceIndex, dst_sub);
        write_ptr(kDesc2 + l.pResource, src);
        w32(kDesc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        w32(kDesc2 + l.SubresourceIndex, src_sub);
        (void)com(list, GraphicsCommandListSlot::CopyTextureRegion,
                  {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
    }

    GuestMemory memory;
    cpu::CpuState cpu;
    std::unique_ptr<D3D12Manager> manager;
    DllExports exports;
    std::unordered_map<std::string, const ExportEntry*> by_name;
    std::unordered_map<u64, std::string> by_thunk;
    bool m_is_64bit;
};

class D3D12MetalTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) {
            GTEST_SKIP() << "no Metal device";
        }
        if (!d3d12_enabled()) GTEST_SKIP() << "D3D12 explicitly disabled by VITREO_D3D12=0";
        h = std::make_unique<Harness>(GetParam());
    }
    std::unique_ptr<Harness> h;
    void check_literal_heap_indices(bool direct_heap, bool strided = false,
                                    bool overwrite = false);
};

INSTANTIATE_TEST_SUITE_P(Bitness, D3D12MetalTest, ::testing::Values(true, false),
                         [](const auto& info) {
                             return info.param ? "x64" : "x86";
                         });

// a07 barriers' compute chain on the GPU: cs_madd (v = v * cs_mul + cs_add
// over a raw UAV at u2, constants at b0) with a root-constant parameter and a
// descriptor table, fed by an upload copy and read back through a copy.
TEST_P(D3D12MetalTest, ComputeDispatchReadsRootConstantsAndATableUav) {
    const bool stream_test = std::getenv("VITREO_D3D12_STREAM_DISPATCH_TEST") != nullptr;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter constants;
    constants.parameter_type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.num_32bit_values = 4;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav.base_shader_register = 2;
    table.ranges.push_back(uav);
    rs.parameters = {constants, table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    ASSERT_TRUE(h->memory.write_bytes(kShader, g_sh_cs_madd, sizeof(g_sh_cs_madd))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_madd));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const GuestAddr upload =
        h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    const GuestAddr data = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                     D3D12_RESOURCE_STATE_COPY_DEST, 256,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 i = 0; i < 64; ++i) h->w32(mapped + i * 4u, i);

    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w64(kDesc + ul.Buffer_FirstElement, 0);
    h->w32(kDesc + ul.Buffer_NumElements, 64);
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {h->cpu_start(heap)}});

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{data}, Harness::wide(0), {upload}, Harness::wide(0),
                  Harness::wide(256)});
    h->transition(list, data, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    h->write_ptr(kArray, heap);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    h->w32(kOut2, 3);  // cs_mul
    h->w32(kOut2 + 4, 7);  // cs_add
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRoot32BitConstants,
                 {{0}, {2}, {kOut2}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{1}, Harness::wide(h->gpu_start(heap))});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    if (stream_test) {
        // Force ordering and reuse the same root constants and table on
        // the other side of the native submission.
        h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->transition(list, data, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    }
    h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    const u32 copies = stream_test ? 64u : 1u;
    for (u32 i = 0; i < copies; ++i) {
        const auto offset = Harness::wide(i * (256u / copies));
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, offset, {data}, offset, Harness::wide(256u / copies)});
    }
    if (stream_test) {
        auto& frontend = h->manager->frontend();
        ASSERT_TRUE(frontend.m_backend.wait_idle());
        ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        const u64 before = frontend.m_backend.recording_generation();
        h->write_ptr(kArray, list);
        (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
        frontend.drain_submissions();
        // The isolated control runs with zero, the streaming fixture with
        // seven commands on either side of the first dispatch.
        const u32 minimum = switches::d3d12::d3d12_stream_list.value_u32();
        if (!switches::d3d12::d3d12_direct.enabled() && (minimum == 0 || minimum == 7)) {
            EXPECT_EQ(frontend.m_backend.recording_generation() - before, minimum ? 2u : 1u);
        }
        ASSERT_TRUE(frontend.m_backend.wait_idle());
    } else {
        h->run(dev, queue, list);
    }

    const std::vector<u8> out = h->read_back(readback, 256);
    for (u32 i = 0; i < 64; ++i) {
        u32 v = 0;
        std::memcpy(&v, out.data() + i * 4u, 4);
        EXPECT_EQ(v, stream_test ? i * 9u + 28u : i * 3u + 7u) << i;
    }
}

/// A resource's final Release under the shared lock answers 0 at once,
/// takes the buffer out of the root-VA span set at once, and destroys it at
/// the next exclusive call (the device's own Release among them, so the
/// device counts without the buffer's reference).
TEST_P(D3D12MetalTest, ResourceFinalReleaseTakenSharedDestroysAtTheNextExclusiveCall) {
    if (!switches::d3d12::d3d12_deferred_release.enabled()) GTEST_SKIP();
    const GuestAddr dev = h->device();
    GuestAddr buffer =
        h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 4096);
    ASSERT_NE(buffer, 0u);
    auto& frontend = h->manager->frontend();
    const auto* resource = frontend.find<Resource>(buffer, Kind::Resource);
    ASSERT_NE(resource, nullptr);
    EXPECT_EQ(frontend.m_buffer_resources.count(resource), 1u);
    const u64 released = frontend.m_objects_released;
    const u32 device_refs = static_cast<u32>(h->com(dev, 1 /* AddRef */, {}));
    EXPECT_EQ(h->com(buffer, 2 /* Release */, {}), 0u);
    EXPECT_EQ(frontend.m_buffer_resources.count(resource), 0u);
    EXPECT_EQ(frontend.m_objects_released, released);
    EXPECT_EQ(h->com(dev, 2 /* Release */, {}), device_refs - 2u);
    EXPECT_EQ(frontend.m_objects_released, released + 1u);
    EXPECT_EQ(frontend.find_object(buffer), nullptr);
    // Any exclusive call reaps: here a command allocator's creation.
    buffer = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 4096);
    ASSERT_NE(buffer, 0u);
    EXPECT_EQ(h->com(buffer, 2 /* Release */, {}), 0u);
    EXPECT_NE(frontend.find_object(buffer), nullptr);
    const GuestAddr allocator =
        h->made(h->com(dev, DeviceSlot::CreateCommandAllocator,
                       {{D3D12_COMMAND_LIST_TYPE_DIRECT},
                        {h->iid(IID_ID3D12COMMANDALLOCATOR)}, {kOut}}));
    EXPECT_NE(allocator, 0u);
    // (The allocator may take the freed interface address.)
    EXPECT_EQ(frontend.find<Resource>(buffer, Kind::Resource), nullptr);
    EXPECT_EQ(frontend.m_objects_released, released + 2u);
    EXPECT_EQ(h->com(allocator, 2 /* Release */, {}), 0u);
}

/// VITREO_D3D12_CMDLIST_FAST_ENTRY: a recording call finds its list through a
/// per-thread cache; destroying a list (any list) moves the generation the
/// cache is checked against, so a list created at a freed list's interface
/// address is looked up again, and a call through a dead list's pointer
/// takes method()'s path (no record, no crash).
TEST_P(D3D12MetalTest, CommandListFastEntryRevalidatesAfterAListIsDestroyed) {
    const GuestAddr dev = h->device();
    auto& frontend = h->manager->frontend();
    const auto commands = [&](GuestAddr list) -> usize {
        const auto* object = frontend.find<CommandList>(list, Kind::CommandList);
        return object != nullptr && object->recording ? object->recording->commands.size()
                                                      : ~usize{0};
    };
    const GuestAddr first = h->list(dev);
    const usize first_base = commands(first);
    h->com(first, GraphicsCommandListSlot::IASetPrimitiveTopology,
           {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
    h->com(first, GraphicsCommandListSlot::IASetPrimitiveTopology,
           {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
    EXPECT_EQ(commands(first), first_base + 2u);
    EXPECT_EQ(h->com(first, GraphicsCommandListSlot::Close, {}), S_OK);
    const u64 generation = fast_entry_generation();
    EXPECT_EQ(h->com(first, 2 /* Release */, {}), 0u);
    EXPECT_EQ(frontend.find_object(first), nullptr);
    EXPECT_GT(fast_entry_generation(), generation);
    const GuestAddr second = h->list(dev);
    ASSERT_NE(second, 0u);
    const usize second_base = commands(second);
    h->com(second, GraphicsCommandListSlot::IASetPrimitiveTopology,
           {{D3D_PRIMITIVE_TOPOLOGY_LINELIST}});
    EXPECT_EQ(commands(second), second_base + 1u);
    if (second != first) {
        // The dead pointer's vtable is still readable guest memory here; the
        // call must not record anywhere.
        h->call(d3d12_method_export_name(
                    "GraphicsCommandList", GraphicsCommandListSlot::IASetPrimitiveTopology),
                {{first}, {D3D_PRIMITIVE_TOPOLOGY_POINTLIST}});
        EXPECT_EQ(commands(second), second_base + 1u);
    }
    EXPECT_EQ(h->com(second, GraphicsCommandListSlot::Close, {}), S_OK);
    EXPECT_EQ(h->com(second, 2 /* Release */, {}), 0u);
}

/// The device's descriptor calls find their device through a per-thread cache
/// (Frontend::device_entry). Another object's pointer never matches it, and
/// destroying a device moves the generation it is checked against, so a call
/// through a dead device writes nothing.
TEST_P(D3D12MetalTest, DeviceFastEntryServesOnlyTheLiveDevice) {
    const GuestAddr dev = h->device();
    auto& frontend = h->manager->frontend();
    const GuestAddr staging =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, false);
    const GuestAddr visible =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, true);
    const auto* const to = frontend.find<DescriptorHeap>(visible, Kind::DescriptorHeap);
    ASSERT_NE(to, nullptr);
    const char* const device_export =
        INTERFACE_TABLES[table_for(Kind::Device)].export_name;
    const u32 increment = static_cast<u32>(
        h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
               {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);
    const u64 from_start = h->cpu_start(staging);
    const u64 to_start = h->cpu_start(visible);
    const GuestAddr buffer =
        h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 4096);
    const u64 va = h->gpu_va(buffer);
    const auto view = [&](GuestAddr self, u32 slot, u32 bytes) {
        h->w64(kBlob, va);
        h->w32(kBlob + 8, bytes);
        (void)h->call(d3d12_method_export_name(device_export, DeviceSlot::CreateConstantBufferView),
                      {{self}, {kBlob}, {from_start + u64{slot} * increment}});
    };
    const auto copy = [&](GuestAddr self, u32 slot) {
        (void)h->call(d3d12_method_export_name(device_export, DeviceSlot::CopyDescriptorsSimple),
                      {{self}, {1}, {to_start + u64{slot} * increment},
                       {from_start + u64{slot} * increment},
                       {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    };
    for (u32 slot = 0; slot < 3; ++slot) {
        view(dev, slot, 256u * (slot + 1u));
        copy(dev, slot);
        EXPECT_EQ(to->records[slot].type, DescriptorType::Cbv);
        EXPECT_EQ(to->records[slot].num_elements, 256u * (slot + 1u));
    }
    // An object of another kind, and an address that is none.
    for (const GuestAddr other : {staging, GuestAddr{kBlob}}) {
        copy(other, 2);
        view(other, 3, 256);
        copy(dev, 3);
        EXPECT_EQ(to->records[3].type, DescriptorType::None);
    }
    view(dev, 3, 512);
    copy(dev, 3);
    EXPECT_EQ(to->records[3].num_elements, 512u);

    EXPECT_EQ(h->com(buffer, 2 /* Release */, {}), 0u);
    EXPECT_EQ(h->com(staging, 2 /* Release */, {}), 0u);
    EXPECT_EQ(h->com(visible, 2 /* Release */, {}), 0u);
    const u64 generation = fast_entry_generation();
    while (h->com(dev, 2 /* Release */, {}) != 0) {}
    ASSERT_EQ(frontend.find_object(dev), nullptr);
    EXPECT_GT(fast_entry_generation(), generation);
    // Learn leaves a call through a released interface undefined; it is
    // answered as method() answers one, not through the stale cache entry.
    EXPECT_EQ(h->call(d3d12_method_export_name(device_export,
                                               DeviceSlot::GetDescriptorHandleIncrementSize),
                      {{dev}, {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}),
              static_cast<u32>(E_INVALIDARG));
}

/// CPU ID3D12Fence::Signal from a second guest thread while the submission
/// thread replays ExecuteCommandLists. Learn (ID3D12Fence::Signal): the
/// fence is set before the call returns; a queue Wait on it releases the
/// queue's later work, in order. With @p queue_waits each list runs behind a
/// queue Wait on the CPU-signalled fence (held until the signaller reaches
/// it, so Signal must pump the held queue); without, nothing waits on that
/// fence and a raising Signal need not wait for the replay in flight.
/// Every list's clear is read back.
void cpu_signal_races_replay(Harness& h, bool queue_waits) {
    constexpr u32 kLists = 24;
    constexpr u64 kStep = 4;            // CPU signals per list
    constexpr GuestAddr kStack2 = kData + 0x3A000;
    const GuestAddr dev = h.device();
    const GuestAddr queue = h.queue(dev);
    const GuestAddr color = h.resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr rtvs = h.heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const u64 rtv = h.cpu_start(rtvs);
    (void)h.com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    const auto make_fence = [&] {
        return h.made(h.com(dev, DeviceSlot::CreateFence,
                            {Harness::wide(0), {0}, {h.iid(IID_ID3D12FENCE)}, {kOut}}));
    };
    const GuestAddr cpu_fence = make_fence();
    const GuestAddr queue_fence = make_fence();
    std::vector<GuestAddr> lists(kLists), outs(kLists);
    const auto rgba = [](u32 i) { return 0xFF550000u | ((255u - i * 7u) << 8) | (i * 7u + 3u); };
    for (u32 i = 0; i < kLists; ++i) {
        outs[i] = h.buffer(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                           256u * 64u);
        lists[i] = h.list(dev);
        const u32 c = rgba(i);
        const float clear[4] = {static_cast<float>(c & 0xFF) / 255.0f,
                                static_cast<float>((c >> 8) & 0xFF) / 255.0f,
                                static_cast<float>((c >> 16) & 0xFF) / 255.0f, 1.0f};
        // kBlob: transition() and copy_to_footprint() write kDesc / kDesc2.
        ASSERT_TRUE(h.memory.write_bytes(kBlob, reinterpret_cast<const u8*>(clear),
                                         sizeof(clear)).is_ok());
        // Several clears and copies so the replay of a list takes a while.
        for (u32 k = 0; k < 8; ++k) {
            (void)h.com(lists[i], GraphicsCommandListSlot::ClearRenderTargetView,
                        {{rtv}, {kBlob}, {0}, {0}});
            h.transition(lists[i], color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                         D3D12_RESOURCE_STATE_COPY_SOURCE);
            h.copy_to_footprint(lists[i], outs[i], color, DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64);
            h.transition(lists[i], color, D3D12_RESOURCE_STATE_COPY_SOURCE,
                         D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        ASSERT_EQ(h.com(lists[i], GraphicsCommandListSlot::Close, {}), S_OK);
    }
    auto& frontend = h.manager->frontend();
    const u64 fast_before = frontend.m_cpu_signals_fast.load();
    const u64 replayed_before = frontend.m_cpu_signals_replayed.load();

    const u64 last = kLists * kStep;
    std::atomic<bool> go{false};
    std::atomic<u32> late{0};
    std::thread signaller([&] {
        cpu::CpuState cpu{};
        cpu.mode = h.ptr_size() == 8 ? cpu::CpuMode::Long : cpu::CpuMode::Protected;
        while (!go.load()) std::this_thread::yield();
        for (u64 v = 1; v <= last; ++v) {
            if (h.com_on(cpu, kStack2, cpu_fence, FenceSlot::Signal, {Harness::wide(v)}) != S_OK) {
                late.fetch_add(1);
            }
            // Set before the call returned.
            if (h.com_on(cpu, kStack2, cpu_fence, FenceSlot::GetCompletedValue, {}, true) < v) {
                late.fetch_add(1);
            }
            if (v % 3 == 0) std::this_thread::sleep_for(std::chrono::microseconds(150));
        }
    });
    go.store(true);
    u32 order_errors = 0;
    for (u32 i = 0; i < kLists; ++i) {
        const u64 target = (i + 1) * kStep;
        if (queue_waits) {
            ASSERT_EQ(h.com(queue, CommandQueueSlot::Wait, {{cpu_fence}, Harness::wide(target)}),
                      S_OK);
        }
        h.write_ptr(kArray, lists[i]);
        (void)h.com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
        ASSERT_EQ(h.com(queue, CommandQueueSlot::Signal, {{queue_fence}, Harness::wide(i + 1)}),
                  S_OK);
        if (queue_waits) {
            // In order: list i's signal is never complete before the CPU
            // reached its wait value (queue fence first, then the CPU fence:
            // the CPU fence only rises).
            for (u32 probe = 0; probe < 4; ++probe) {
                const u64 done = h.com(queue_fence, FenceSlot::GetCompletedValue, {}, true);
                const u64 cpu_now = h.com(cpu_fence, FenceSlot::GetCompletedValue, {}, true);
                if (done >= 1 && done <= kLists && cpu_now < done * kStep) ++order_errors;
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
    }
    // Both fences reach their last values: SetEventOnCompletion(NULL) blocks
    // until they do (no deadlock between the held queue and the signaller).
    ASSERT_EQ(h.com(queue_fence, FenceSlot::SetEventOnCompletion,
                    {Harness::wide(kLists), {0}}), S_OK);
    signaller.join();
    ASSERT_EQ(h.com(cpu_fence, FenceSlot::SetEventOnCompletion, {Harness::wide(last), {0}}),
              S_OK);
    EXPECT_EQ(late.load(), 0u);
    EXPECT_EQ(order_errors, 0u);
    EXPECT_EQ(h.com(cpu_fence, FenceSlot::GetCompletedValue, {}, true), last);
    EXPECT_EQ(h.com(queue_fence, FenceSlot::GetCompletedValue, {}, true), u64{kLists});
    for (u32 i = 0; i < kLists; ++i) {
        const std::vector<u8> pixels = h.read_back(outs[i], 256u * 64u);
        u32 wrong = 0;
        for (u32 y = 0; y < 64; ++y) {
            for (u32 x = 0; x < 64; ++x) {
                u32 v = 0;
                std::memcpy(&v, pixels.data() + y * 256u + x * 4u, 4);
                wrong += v != rgba(i);
            }
        }
        u32 first = 0;
        std::memcpy(&first, pixels.data(), 4);
        EXPECT_EQ(wrong, 0u) << "list " << i << " texel(0,0)=" << std::hex << first
                             << " want " << rgba(i);
    }
    const u64 fast = frontend.m_cpu_signals_fast.load() - fast_before;
    const u64 replayed = frontend.m_cpu_signals_replayed.load() - replayed_before;
    EXPECT_EQ(fast + replayed, last);
    if (switches::d3d12::d3d12_cpu_signal_fast.enabled()) {
        if (queue_waits) {
            // Each held Wait is released by a Signal that pumps.
            EXPECT_GE(replayed, 1u);
        } else {
            EXPECT_EQ(replayed, 0u);
            EXPECT_EQ(fast, last);
        }
    } else {
        EXPECT_EQ(fast, 0u);
    }
}

TEST_P(D3D12MetalTest, CpuFenceSignalRacingReplayWithoutAQueueWait) {
    cpu_signal_races_replay(*h, false);
}

TEST_P(D3D12MetalTest, CpuFenceSignalRacingReplayReleasesHeldQueueWaitsInOrder) {
    cpu_signal_races_replay(*h, true);
}

TEST_P(D3D12MetalTest, MidBatchSubmitPreservesCrossListCopies) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    const char* bench = std::getenv("VITREO_D3D12_EARLY_SUBMIT_BENCH");
    const u32 words = bench
        ? static_cast<u32>(std::clamp(std::atoi(bench), 512, 8192)) : 512u;
    const usize bytes = words * sizeof(u32);
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr source = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, bytes);
    const GuestAddr intermediate = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COPY_DEST, bytes);
    const GuestAddr destination = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, bytes);
    ASSERT_EQ(h->com(source, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    std::vector<u32> expected(words);
    for (u32 i = 0; i < words; ++i) {
        expected[i] = 0xA5A50000u ^ (i * 131u);
        h->w32(mapped + i * sizeof(u32), expected[i]);
    }
    (void)h->com(source, ResourceSlot::Unmap, {{0}, {0}});

    const auto copy_words = [&](GuestAddr list, GuestAddr out, GuestAddr in, u32 begin, u32 end) {
        for (u32 i = begin; i < end; ++i) {
            const auto offset = Harness::wide(i * sizeof(u32));
            (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                         {{out}, offset, {in}, offset, Harness::wide(sizeof(u32))});
        }
    };
    const GuestAddr first = h->list(dev);
    const GuestAddr second = h->list(dev);
    copy_words(first, intermediate, source, 0, words / 2);
    copy_words(second, intermediate, source, words / 2, words);
    ASSERT_EQ(h->com(first, GraphicsCommandListSlot::Close, {}), S_OK);
    ASSERT_EQ(h->com(second, GraphicsCommandListSlot::Close, {}), S_OK);
    const GuestAddr consumer = h->list(dev);
    // A valid predication reset keeps the consumer out of the parallel
    // producer run and leaves its copies unconditional.
    (void)h->com(consumer, GraphicsCommandListSlot::SetPredication,
                 {{0}, Harness::wide(0), {D3D12_PREDICATION_OP_EQUAL_ZERO}});
    h->transition(consumer, intermediate, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy_words(consumer, destination, intermediate, 0, words);
    ASSERT_EQ(h->com(consumer, GraphicsCommandListSlot::Close, {}), S_OK);

    h->write_ptr(kArray, first);
    h->write_ptr(kArray + h->ptr_size(), second);
    h->write_ptr(kArray + 2 * h->ptr_size(), consumer);
    const GuestAddr fence = h->made(h->com(dev, DeviceSlot::CreateFence,
        {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
    auto& frontend = h->manager->frontend();
    auto& backend = frontend.m_backend;
    ASSERT_TRUE(backend.wait_idle());
    const u64 before = backend.recording_generation();
    const u64 parallel_before = frontend.m_parallel_replay_lists.load();
    const u64 start = bench ? ::vitreo::graphics::frame_profile::now_ns() : 0;
    (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{3}, {kArray}});
    frontend.drain_submissions();
    if (!switches::d3d12::d3d12_direct.enabled()) {
        const bool parallel = switches::d3d12::d3d12_parallel_replay.enabled();
        const u32 minimum = switches::d3d12::d3d12_early_submit.value_u32();
        const u32 consumer_commands = words + 2; // predication reset and transition
        const bool early = parallel && minimum != 0 && minimum <= consumer_commands;
        EXPECT_EQ(backend.recording_generation() - before, early ? 2u : 1u);
        EXPECT_EQ(frontend.m_parallel_replay_lists.load() - parallel_before, parallel ? 2u : 0u);
    }
    ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, Harness::wide(1)}), S_OK);
    ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion, {Harness::wide(1), {0}}), S_OK);
    if (bench) {
        const double elapsed = static_cast<double>(
            ::vitreo::graphics::frame_profile::now_ns() - start) / 1e6;
        std::fprintf(stderr, "[d3d12-early-submit-bench] %.3f ms\n", elapsed);
    }
    const auto result = h->read_back(destination, bytes);
    ASSERT_EQ(result.size(), bytes);
    std::vector<u32> actual(words);
    std::memcpy(actual.data(), result.data(), bytes);
    EXPECT_EQ(actual, expected);
}

TEST_P(D3D12MetalTest, StreamedListPreservesCopiesAcrossTheNativeBoundary) {
    const char* bench = std::getenv("VITREO_D3D12_STREAM_LIST_BENCH");
    const u32 words = bench
        ? static_cast<u32>(std::clamp(std::atoi(bench), 512, 65536)) : 512u;
    const usize bytes = words * sizeof(u32);
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr source = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, bytes);
    const GuestAddr intermediate = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COPY_DEST, bytes);
    const GuestAddr destination = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, bytes);
    ASSERT_EQ(h->com(source, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    std::vector<u32> expected(words);
    for (u32 i = 0; i < words; ++i) expected[i] = 0x3a5a0000u ^ (i * 131u);
    ASSERT_TRUE(h->memory.write_bytes(mapped, reinterpret_cast<const u8*>(expected.data()),
                                      bytes).is_ok());
    (void)h->com(source, ResourceSlot::Unmap, {{0}, {0}});

    const GuestAddr list = h->list(dev);
    const auto copy_words = [&](GuestAddr out, GuestAddr in) {
        for (u32 i = 0; i < words; ++i) {
            const auto offset = Harness::wide(i * sizeof(u32));
            (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                         {{out}, offset, {in}, offset, Harness::wide(sizeof(u32))});
        }
    };
    copy_words(intermediate, source);
    h->transition(list, intermediate, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy_words(destination, intermediate);
    h->transition(list, intermediate, D3D12_RESOURCE_STATE_COPY_SOURCE,
                  D3D12_RESOURCE_STATE_COPY_DEST);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);

    auto& frontend = h->manager->frontend();
    ASSERT_TRUE(frontend.m_backend.wait_idle());
    h->write_ptr(kArray, list);
    const GuestAddr fence = h->made(h->com(dev, DeviceSlot::CreateFence,
        {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
    const u32 iterations = bench ? 7u : 1u;
    for (u32 iteration = 0; iteration < iterations; ++iteration) {
        const u64 before = frontend.m_backend.recording_generation();
        const u64 start = ::vitreo::graphics::frame_profile::now_ns();
        (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
        frontend.drain_submissions();
        const u64 replayed = ::vitreo::graphics::frame_profile::now_ns();
        if (!switches::d3d12::d3d12_direct.enabled()) {
            const u32 minimum = switches::d3d12::d3d12_stream_list.value_u32();
            EXPECT_EQ(frontend.m_backend.recording_generation() - before,
                      minimum != 0 && minimum <= words ? 2u : 1u);
        }
        const auto value = Harness::wide(iteration + 1u);
        ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, value}), S_OK);
        ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion, {value, {0}}), S_OK);
        if (bench && iteration >= 2) {
            const u64 finished = ::vitreo::graphics::frame_profile::now_ns();
            std::fprintf(stderr, "[d3d12-stream-list] replay=%.3fms fence=%.3fms\n",
                         static_cast<double>(replayed - start) / 1e6,
                         static_cast<double>(finished - start) / 1e6);
        }
    }
    const auto result = h->read_back(destination, bytes);
    ASSERT_EQ(result.size(), bytes);
    std::vector<u32> actual(words);
    std::memcpy(actual.data(), result.data(), bytes);
    EXPECT_EQ(actual, expected);
}

// ClearUnorderedAccessViewUint on buffer views (D3D11.3 5.2.3.2, the D3D12
// clear's contract: a raw or structured view takes Values[0] as the 32-bit
// word of every element; a typed view stores the format's texel of the
// values, UINT channels taking each value's low bits). The clears run in
// order: a whole-buffer clear of one repeated byte, a raw clear of a word
// that is not one byte over a range larger than 64 KiB, and a typed
// R16G16_UINT clear of a short range; every word outside a clear keeps the
// earlier value.
TEST_P(D3D12MetalTest, BufferUavClearsWriteTheirElementsInOrder) {
    constexpr u32 kWords = 40960;   // 160 KiB
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr data = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kWords * 4u,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, kWords * 4u);
    const GuestAddr visible = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, true);
    const GuestAddr offline = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, false);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);

    struct View {
        u32 format;
        u32 first;
        u32 count;
        u32 flags;
    };
    const View views[3] = {
        {DXGI_FORMAT_R32_TYPELESS, 0, kWords, D3D12_BUFFER_UAV_FLAG_RAW},
        {DXGI_FORMAT_R32_TYPELESS, 1000, 35000, D3D12_BUFFER_UAV_FLAG_RAW},
        {DXGI_FORMAT_R16G16_UINT, 36500, 100, 0},
    };
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    for (u32 i = 0; i < 3; ++i) {
        h->zero(kDesc, ul.size);
        h->w32(kDesc + ul.Format, views[i].format);
        h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
        h->w64(kDesc + ul.Buffer_FirstElement, views[i].first);
        h->w32(kDesc + ul.Buffer_NumElements, views[i].count);
        h->w32(kDesc + ul.Buffer_Flags, views[i].flags);
        for (const GuestAddr heap : {visible, offline}) {
            (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                         {{data}, {0}, {kDesc}, {h->cpu_start(heap) + i * u64{increment}}});
        }
    }
    const u32 values[3][4] = {
        {0xA5A5A5A5u, 0u, 0u, 0u},
        {0x01020304u, 0u, 0u, 0u},
        {0x2222u, 0x3333u, 0x4444u, 0x5555u},
    };
    const GuestAddr list = h->list(dev);
    h->write_ptr(kArray, visible);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    for (u32 i = 0; i < 3; ++i) {
        ASSERT_TRUE(h->memory.write_bytes(kDesc2, reinterpret_cast<const u8*>(values[i]),
                                          sizeof(values[i])).is_ok());
        (void)h->com(list, GraphicsCommandListSlot::ClearUnorderedAccessViewUint,
                     {Harness::wide(h->gpu_start(visible) + i * u64{increment}),
                      {h->cpu_start(offline) + i * u64{increment}},  // SIZE_T
                      {data}, {kDesc2}, {0}, {0}});
    }
    h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                  Harness::wide(kWords * 4u)});
    h->run(dev, queue, list);

    const std::vector<u8> out = h->read_back(readback, kWords * 4u);
    u32 mismatches = 0;
    for (u32 w = 0; w < kWords; ++w) {
        u32 expected = 0xA5A5A5A5u;
        if (w >= 1000 && w < 36000) expected = 0x01020304u;
        if (w >= 36500 && w < 36600) expected = 0x33332222u;
        u32 got = 0;
        std::memcpy(&got, out.data() + static_cast<usize>(w) * 4u, 4);
        if (got != expected && ++mismatches <= 8) {
            ADD_FAILURE() << "word " << w << ": 0x" << std::hex << got << ", expected 0x"
                          << expected;
        }
    }
    EXPECT_EQ(mismatches, 0u);
}

// a03 rtv_dsv on the GPU: a full RTV clear, then a rectangle clear (stored
// as encoded texels, D3D 3.2 UNORM conversion: 0.5 -> 128, 0.25 -> 64), and
// a D32_FLOAT depth clear with a rectangle (a03 "ds mip0 (0.75, rect x<2 =
// 0.5)"), both read back through footprint copies.
TEST_P(D3D12MetalTest, ClearsWithRectanglesReachTheTextures) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr depth = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, DXGI_FORMAT_D32_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const GuestAddr color_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr depth_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const GuestAddr dsvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
    const u64 rtv = h->cpu_start(rtvs);
    const u64 dsv = h->cpu_start(dsvs);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    (void)h->com(dev, DeviceSlot::CreateDepthStencilView, {{depth}, {0}, {dsv}});

    const GuestAddr list = h->list(dev);
    const float kHalf[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    const float kGreen[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    ASSERT_TRUE(h->memory.write_bytes(kDesc, reinterpret_cast<const u8*>(kHalf), sizeof(kHalf)).is_ok());
    (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                 {{rtv}, {kDesc}, {0}, {0}});
    ASSERT_TRUE(h->memory.write_bytes(kDesc + 0x20, reinterpret_cast<const u8*>(kGreen), sizeof(kGreen)).is_ok());
    const i32 rect[4] = {1, 1, 3, 3};
    ASSERT_TRUE(h->memory.write_bytes(kDesc + 0x40, reinterpret_cast<const u8*>(rect), sizeof(rect)).is_ok());
    (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                 {{rtv}, {kDesc + 0x20}, {1}, {kDesc + 0x40}});
    const auto f32_arg = [](float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        return Harness::Arg{bits};
    };
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{dsv}, {D3D12_CLEAR_FLAG_DEPTH}, f32_arg(0.75f), {0}, {0}, {0}});
    const i32 drect[4] = {0, 0, 2, 4};
    ASSERT_TRUE(h->memory.write_bytes(kDesc + 0x60, reinterpret_cast<const u8*>(drect), sizeof(drect)).is_ok());
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{dsv}, {D3D12_CLEAR_FLAG_DEPTH}, f32_arg(0.5f), {0}, {1},
                  {kDesc + 0x60}});
    h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->transition(list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4);
    h->copy_to_footprint(list, depth_out, depth, DXGI_FORMAT_R32_TYPELESS, 4, 4);
    h->run(dev, queue, list);

    const std::vector<u8> pixels = h->read_back(color_out, 1024);
    const auto texel = [&](u32 x, u32 y) {
        u32 v = 0;
        std::memcpy(&v, pixels.data() + y * 256u + x * 4u, 4);
        return v;
    };
    EXPECT_EQ(texel(0, 0), 0xFF4080FFu);  // R=FF G=80 B=40 A=FF, little endian
    EXPECT_EQ(texel(3, 3), 0xFF4080FFu);
    EXPECT_EQ(texel(1, 1), 0xFF00FF00u);
    EXPECT_EQ(texel(2, 2), 0xFF00FF00u);
    EXPECT_EQ(texel(3, 1), 0xFF4080FFu);

    const std::vector<u8> depths = h->read_back(depth_out, 1024);
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            float d = 0.0f;
            std::memcpy(&d, depths.data() + y * 256u + x * 4u, 4);
            EXPECT_EQ(d, x < 2 ? 0.5f : 0.75f) << x << "," << y;
        }
    }
}

// Which resources the backend makes for format-reinterpreting views (and so
// without lossless compression): Learn ("Format casting") lets a TYPELESS
// resource be viewed as any member of its family and a castable-format list
// widen that; a one-plane depth resource's SRVs read the depth plane in the
// storage format, and only a stencil plane (X24/X32_TYPELESS_G8) needs a
// reinterpreting view.
TEST(D3D12FormatViews, OnlyCastsAndStencilPlanesNeedReinterpretingViews) {
    const auto needs = [](u32 format, u32 flags, bool cast = false) {
        ResourceDescription d{};
        d.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.format = format;
        d.flags = flags;
        d.cast_views = cast;
        return texture_needs_format_views(d);
    };
    constexpr u32 kDs = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    EXPECT_FALSE(needs(DXGI_FORMAT_R32_TYPELESS, kDs));
    EXPECT_FALSE(needs(DXGI_FORMAT_R16_TYPELESS, kDs));
    EXPECT_FALSE(needs(DXGI_FORMAT_D32_FLOAT, kDs));
    EXPECT_TRUE(needs(DXGI_FORMAT_R24G8_TYPELESS, kDs));
    EXPECT_TRUE(needs(DXGI_FORMAT_R32G8X24_TYPELESS, kDs));
    EXPECT_TRUE(needs(DXGI_FORMAT_R32_TYPELESS, 0));  // R32_FLOAT / R32_UINT views
    EXPECT_TRUE(needs(DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET));
    EXPECT_FALSE(needs(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET));
    EXPECT_TRUE(needs(DXGI_FORMAT_R8G8B8A8_UNORM, 0, true));
}

// DiscardResource (Learn: "the contents become undefined") on the GPU. Only
// what is written after it is defined, so each target is discarded whole
// (a null region for the colour target, D3D12_DISCARD_REGION {NumRects 0,
// pRects null, FirstSubresource 0, NumSubresources 1} for the depth one)
// and then cleared through a rectangle: the rectangle reads back exactly.
TEST_P(D3D12MetalTest, RectangleClearsAfterADiscardReachTheTextures) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr depth = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, DXGI_FORMAT_D32_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const GuestAddr color_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr depth_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const GuestAddr dsvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
    const u64 rtv = h->cpu_start(rtvs);
    const u64 dsv = h->cpu_start(dsvs);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    (void)h->com(dev, DeviceSlot::CreateDepthStencilView, {{depth}, {0}, {dsv}});
    const auto f32_arg = [](float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        return Harness::Arg{bits};
    };

    const GuestAddr list = h->list(dev);
    const float kRed[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const float kHalf[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    ASSERT_TRUE(h->memory.write_bytes(kDesc, reinterpret_cast<const u8*>(kRed), sizeof(kRed)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kDesc + 0x20, reinterpret_cast<const u8*>(kHalf), sizeof(kHalf)).is_ok());
    const i32 rect[4] = {1, 0, 4, 4};
    ASSERT_TRUE(h->memory.write_bytes(kDesc + 0x40, reinterpret_cast<const u8*>(rect), sizeof(rect)).is_ok());
    // D3D12_DISCARD_REGION: NumRects 0, pRects null, FirstSubresource 0,
    // NumSubresources 1.
    const auto& dl = layout::D3D12_DISCARD_REGION[GetParam() ? 1 : 0];
    std::vector<u8> region(dl.size, 0);
    const u32 one = 1;
    std::memcpy(region.data() + dl.NumSubresources, &one, 4);
    ASSERT_TRUE(h->memory.write_bytes(kDesc + 0x60, region.data(), region.size()).is_ok());

    (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView, {{rtv}, {kDesc}, {0}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{dsv}, {D3D12_CLEAR_FLAG_DEPTH}, f32_arg(0.25f), {0}, {0}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::DiscardResource, {{color}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::DiscardResource, {{depth}, {kDesc + 0x60}});
    (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                 {{rtv}, {kDesc + 0x20}, {1}, {kDesc + 0x40}});
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{dsv}, {D3D12_CLEAR_FLAG_DEPTH}, f32_arg(0.75f), {0}, {1}, {kDesc + 0x40}});
    h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->transition(list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4);
    h->copy_to_footprint(list, depth_out, depth, DXGI_FORMAT_R32_TYPELESS, 4, 4);
    h->run(dev, queue, list);

    const std::vector<u8> pixels = h->read_back(color_out, 1024);
    const std::vector<u8> depths = h->read_back(depth_out, 1024);
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 1; x < 4; ++x) {  // column 0 is undefined
            u32 v = 0;
            std::memcpy(&v, pixels.data() + y * 256u + x * 4u, 4);
            EXPECT_EQ(v, 0xFF4080FFu) << x << "," << y;
            float d = 0.0f;
            std::memcpy(&d, depths.data() + y * 256u + x * 4u, 4);
            EXPECT_EQ(d, 0.75f) << x << "," << y;
        }
    }
}

// Learn (CopyTextureRegion): depth and stencil are separate subresources, so
// a plane-0 copy leaves stencil and a plane-1 copy leaves depth. One mip and
// one slice: subresource 0 is the depth plane, 1 the stencil plane. D24's
// depth footprint is UNORM24 in an R32 row (a05 clear "D24S8", nearest even:
// 0.5 -> 0x800000, 1 -> 0xFFFFFF) and the stencil plane is the R8 byte.
TEST_P(D3D12MetalTest, DepthAndStencilPlanesCopyApart) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr src = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, DXGI_FORMAT_D24_UNORM_S8_UINT,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const GuestAddr dst = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, DXGI_FORMAT_D24_UNORM_S8_UINT,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const GuestAddr depth_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr stencil_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr depth_out2 = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                           D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr stencil_out2 = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr src_dsv = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
    const GuestAddr dst_dsv = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
    (void)h->com(dev, DeviceSlot::CreateDepthStencilView,
                 {{src}, {0}, {h->cpu_start(src_dsv)}});
    (void)h->com(dev, DeviceSlot::CreateDepthStencilView,
                 {{dst}, {0}, {h->cpu_start(dst_dsv)}});

    const GuestAddr list = h->list(dev);
    const auto f32_arg = [](float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        return Harness::Arg{bits};
    };
    const u32 both = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{h->cpu_start(src_dsv)}, {both}, f32_arg(0.5f), {0x5A}, {0}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{h->cpu_start(dst_dsv)}, {both}, f32_arg(1.0f), {0x11}, {0}, {0}});
    h->transition(list, src, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->transition(list, dst, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                  D3D12_RESOURCE_STATE_COPY_DEST);
    h->copy_subresource(list, dst, 0, src, 0);
    h->transition(list, dst, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, depth_out, dst, DXGI_FORMAT_R32_TYPELESS, 4, 4, 0);
    h->copy_to_footprint(list, stencil_out, dst, DXGI_FORMAT_R8_TYPELESS, 4, 4, 1);
    h->transition(list, dst, D3D12_RESOURCE_STATE_COPY_SOURCE,
                  D3D12_RESOURCE_STATE_COPY_DEST);
    h->copy_subresource(list, dst, 1, src, 1);
    h->transition(list, dst, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, depth_out2, dst, DXGI_FORMAT_R32_TYPELESS, 4, 4, 0);
    h->copy_to_footprint(list, stencil_out2, dst, DXGI_FORMAT_R8_TYPELESS, 4, 4, 1);
    h->run(dev, queue, list);

    const std::vector<u8> depth = h->read_back(depth_out, 1024);
    const std::vector<u8> stencil = h->read_back(stencil_out, 1024);
    const std::vector<u8> depth_after = h->read_back(depth_out2, 1024);
    const std::vector<u8> stencil_after = h->read_back(stencil_out2, 1024);
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            u32 d = 0;
            std::memcpy(&d, depth.data() + y * 256u + x * 4u, 4);
            EXPECT_EQ(d, 0x800000u) << "depth " << x << "," << y;
            EXPECT_EQ(stencil[y * 256u + x], 0x11) << "stencil " << x << "," << y;
            u32 d2 = 0;
            std::memcpy(&d2, depth_after.data() + y * 256u + x * 4u, 4);
            EXPECT_EQ(d2, 0x800000u) << "depth after stencil copy " << x << "," << y;
            EXPECT_EQ(stencil_after[y * 256u + x], 0x5A)
                << "stencil after stencil copy " << x << "," << y;
        }
    }
}

// Learn (ResolveSubresource, D3D12_RESOLVE_MODE_AVERAGE): the resolve with
// no mode is the average of the samples, and AVERAGE includes the depth
// plane. A 2x depth buffer whose samples were uploaded as 0.25 and 0.75
// therefore resolves to 0.5. Those two values are the bytes written into
// the footprint (sample 0, then sample 1, the order CopyTextureRegion of a
// multisampled depth uses). 0.25 and 0.75 are exact float32, and so is
// their mean.
TEST_P(D3D12MetalTest, DepthResolveAveragesTheTwoSamples) {
    constexpr u32 kSize = 2;
    constexpr u32 kPitch = 256;
    constexpr u32 kSamples = 2;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr src = h->texture(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize, DXGI_FORMAT_D32_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, kSamples);
    const GuestAddr dst = h->texture(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RESOLVE_DEST,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize, DXGI_FORMAT_D32_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, 1);
    const GuestAddr upload = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 4096);
    const GuestAddr samples_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    const GuestAddr resolved_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 4096);

    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    const float sample0 = 0.25f;
    const float sample1 = 0.75f;
    for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
            const usize at = static_cast<usize>(y) * kPitch +
                             static_cast<usize>(x) * kSamples * 4u;
            ASSERT_TRUE(h->memory
                            .write_bytes(mapped + at,
                                         reinterpret_cast<const u8*>(&sample0), 4)
                            .is_ok());
            ASSERT_TRUE(h->memory
                            .write_bytes(mapped + at + 4,
                                         reinterpret_cast<const u8*>(&sample1), 4)
                            .is_ok());
        }
    }
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

    const GuestAddr list = h->list(dev);
    const auto& loc = layout::D3D12_TEXTURE_COPY_LOCATION[GetParam()];
    h->zero(kDesc, loc.size);
    h->zero(kDesc2, loc.size);
    h->write_ptr(kDesc + loc.pResource, src);
    h->w32(kDesc + loc.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
    h->write_ptr(kDesc2 + loc.pResource, upload);
    h->w32(kDesc2 + loc.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
    h->w32(kDesc2 + loc.PlacedFootprint_Footprint_Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc2 + loc.PlacedFootprint_Footprint_Width, kSize);
    h->w32(kDesc2 + loc.PlacedFootprint_Footprint_Height, kSize);
    h->w32(kDesc2 + loc.PlacedFootprint_Footprint_Depth, 1);
    h->w32(kDesc2 + loc.PlacedFootprint_Footprint_RowPitch, kPitch);
    (void)h->com(list, GraphicsCommandListSlot::CopyTextureRegion,
                 {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
    h->transition(list, src, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, samples_out, src, DXGI_FORMAT_R32_TYPELESS, kSize,
                         kSize);
    h->transition(list, src, D3D12_RESOURCE_STATE_COPY_SOURCE,
                  D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::ResolveSubresource,
                 {{dst}, {0}, {src}, {0}, {DXGI_FORMAT_D32_FLOAT}});
    h->transition(list, dst, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, resolved_out, dst, DXGI_FORMAT_R32_TYPELESS, kSize,
                         kSize);
    h->run(dev, queue, list);

    const std::vector<u8> samples = h->read_back(samples_out, kPitch * kSize);
    const std::vector<u8> resolved = h->read_back(resolved_out, kPitch * kSize);
    for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
            float s0 = 0.0f;
            float s1 = 0.0f;
            float got = 0.0f;
            const usize sample_at = static_cast<usize>(y) * kPitch +
                                    static_cast<usize>(x) * kSamples * 4u;
            const usize resolved_at =
                static_cast<usize>(y) * kPitch + static_cast<usize>(x) * 4u;
            std::memcpy(&s0, samples.data() + sample_at, 4);
            std::memcpy(&s1, samples.data() + sample_at + 4, 4);
            std::memcpy(&got, resolved.data() + resolved_at, 4);
            EXPECT_EQ(s0, 0.25f) << x << "," << y;
            EXPECT_EQ(s1, 0.75f) << x << "," << y;
            EXPECT_EQ(got, 0.5f) << x << "," << y;
        }
    }
}

// Learn (ResolveSubresource): a depth-stencil format's stencil plane is its
// own subresource (one mip, one slice: subresource 1). The same average of
// the stored samples applies. Both samples are the clear (0x3C), so the
// average is 0x3C, and the depth plane of the destination stays the 0 it
// was created with. The source is typeless so the stencil plane can be
// read as its own view (R24G8_TYPELESS, DSV D24).
TEST_P(D3D12MetalTest, StencilResolveAveragesTheStoredSamples) {
    constexpr u32 kSize = 4;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr src = h->texture(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize,
        DXGI_FORMAT_R24G8_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, 2);
    const GuestAddr dst = h->texture(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RESOLVE_DEST,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize,
        DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
        1);
    const GuestAddr depth_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    const GuestAddr stencil_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    const GuestAddr dsvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
    const auto& dsv = layout::D3D12_DEPTH_STENCIL_VIEW_DESC[GetParam()];
    h->zero(kDesc, dsv.size);
    h->w32(kDesc + dsv.Format, DXGI_FORMAT_D24_UNORM_S8_UINT);
    h->w32(kDesc + dsv.ViewDimension, D3D12_DSV_DIMENSION_TEXTURE2DMS);
    (void)h->com(dev, DeviceSlot::CreateDepthStencilView,
                 {{src}, {kDesc}, {h->cpu_start(dsvs)}});

    const GuestAddr list = h->list(dev);
    const auto f32_arg = [](float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        return Harness::Arg{bits};
    };
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{h->cpu_start(dsvs)},
                  {D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL},
                  f32_arg(0.5f),
                  {0x3C},
                  {0},
                  {0}});
    h->transition(list, src, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                  D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::ResolveSubresource,
                 {{dst},
                  {1},
                  {src},
                  {1},
                  {DXGI_FORMAT_X24_TYPELESS_G8_UINT}});
    h->transition(list, dst, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, depth_out, dst, DXGI_FORMAT_R32_TYPELESS, kSize,
                         kSize, 0);
    h->copy_to_footprint(list, stencil_out, dst, DXGI_FORMAT_R8_TYPELESS, kSize,
                         kSize, 1);
    h->run(dev, queue, list);

    const std::vector<u8> depth = h->read_back(depth_out, 4096);
    const std::vector<u8> stencil = h->read_back(stencil_out, 4096);
    for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
            u32 d = 0;
            std::memcpy(&d, depth.data() + y * 256u + x * 4u, 4);
            EXPECT_EQ(d, 0u) << "depth " << x << "," << y;
            EXPECT_EQ(stencil[y * 256u + x], 0x3C) << "stencil " << x << "," << y;
        }
    }
}

// Learn (ResolveSubresource): resolving the depth plane of a combined
// depth-stencil buffer averages that plane and leaves the destination's
// stencil plane alone. Both depth samples are the clear 0.5, whose UNORM24
// encoding is 0x800000 (measured, a05 "D24S8").
TEST_P(D3D12MetalTest, DepthResolveLeavesTheStencilPlane) {
    constexpr u32 kSize = 4;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr src = h->texture(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize,
        DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
        2);
    const GuestAddr dst = h->texture(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RESOLVE_DEST,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize,
        DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
        1);
    const GuestAddr depth_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    const GuestAddr stencil_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    const GuestAddr dsvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
    (void)h->com(dev, DeviceSlot::CreateDepthStencilView,
                 {{src}, {0}, {h->cpu_start(dsvs)}});

    const GuestAddr list = h->list(dev);
    const auto f32_arg = [](float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        return Harness::Arg{bits};
    };
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{h->cpu_start(dsvs)},
                  {D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL},
                  f32_arg(0.5f),
                  {0x3C},
                  {0},
                  {0}});
    h->transition(list, src, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                  D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::ResolveSubresource,
                 {{dst}, {0}, {src}, {0}, {DXGI_FORMAT_D24_UNORM_S8_UINT}});
    h->transition(list, dst, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, depth_out, dst, DXGI_FORMAT_R32_TYPELESS, kSize,
                         kSize, 0);
    h->copy_to_footprint(list, stencil_out, dst, DXGI_FORMAT_R8_TYPELESS, kSize,
                         kSize, 1);
    h->run(dev, queue, list);

    const std::vector<u8> depth = h->read_back(depth_out, 4096);
    const std::vector<u8> stencil = h->read_back(stencil_out, 4096);
    for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
            u32 d = 0;
            std::memcpy(&d, depth.data() + y * 256u + x * 4u, 4);
            EXPECT_EQ(d, 0x800000u) << "depth " << x << "," << y;
            EXPECT_EQ(stencil[y * 256u + x], 0) << "stencil " << x << "," << y;
        }
    }
}

// Learn (UMA Optimizations): CPU-visible CUSTOM heaps hold opaque textures,
// accessed by subresource transfers. Winoracle WARP accepts the two cache
// modes for both shapes. The hardware a02 probe verifies opaque Map semantics.
TEST_P(D3D12MetalTest, CpuVisibleHeapPlacesOpaqueTexturesAndMappedBuffers) {
    constexpr u64 kPlacement = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    constexpr u64 kHeapBytes = 4 * kPlacement;
    constexpr u32 kWidth = 32, kHeight = 8;
    constexpr GuestAddr kSource = kData + 0x18000;
    constexpr GuestAddr kDestination = kData + 0x1C000;
    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    const auto& hp = layout::D3D12_HEAP_PROPERTIES[GetParam()];
    const GuestAddr dev = h->device();
    ASSERT_EQ(h->com(dev, DeviceSlot::GetCustomHeapProperties,
                     {{kOut2}, {0}, {D3D12_HEAP_TYPE_GPU_UPLOAD}}), kOut2);
    EXPECT_EQ(h->r32(kOut2 + hp.Type), D3D12_HEAP_TYPE_CUSTOM);
    EXPECT_EQ(h->r32(kOut2 + hp.CPUPageProperty), D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
    EXPECT_EQ(h->r32(kOut2 + hp.MemoryPoolPreference), D3D12_MEMORY_POOL_L0);
    const GuestAddr queue = h->queue(dev);
    const GuestAddr output = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 4);

    struct HeapCase { u32 type; u32 cache; u32 pool; };
    const std::array heaps{
        HeapCase{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                 D3D12_MEMORY_POOL_L0},
        HeapCase{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE,
                 D3D12_MEMORY_POOL_L0},
        HeapCase{D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                 D3D12_MEMORY_POOL_UNKNOWN},
    };
    for (const auto& [type, cache, pool] : heaps) {
        SCOPED_TRACE(type);
        SCOPED_TRACE(cache);
        h->zero(kDesc, hd.size);
        h->w64(kDesc + hd.SizeInBytes, kHeapBytes);
        h->w32(kDesc + hd.Properties_Type, type);
        h->w32(kDesc + hd.Properties_CPUPageProperty, cache);
        h->w32(kDesc + hd.Properties_MemoryPoolPreference, pool);
        const GuestAddr heap = h->made(h->com(
            dev, DeviceSlot::CreateHeap,
            {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
        ASSERT_NE(heap, 0u);

        auto place = [&](u64 offset) {
            return h->com(
                dev, DeviceSlot::CreatePlacedResource,
                {{heap}, Harness::wide(offset), {kDesc2},
                 {D3D12_RESOURCE_STATE_COMMON}, {0},
                 {h->iid(IID_ID3D12RESOURCE)}, {kOut}});
        };
        h->zero(kDesc2, rd.size);
        h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
        h->w64(kDesc2 + rd.Width, kPlacement);
        h->w32(kDesc2 + rd.Height, 1);
        ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
        ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
        h->w32(kDesc2 + rd.SampleDesc_Count, 1);
        h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
        const GuestAddr buffer = h->made(place(kPlacement));
        ASSERT_NE(buffer, 0u);
        ASSERT_EQ(h->com(buffer, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        const GuestAddr mapped = h->read_ptr(kOut2);
        ASSERT_NE(mapped, 0u);
        EXPECT_EQ(h->r32(mapped), 0u);
        constexpr u32 kWord = 0x174CD6AB;
        h->w32(mapped, kWord);
        const GuestAddr list = h->list(dev);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{output}, Harness::wide(0), {buffer}, Harness::wide(0),
                      Harness::wide(sizeof(kWord))});
        h->run(dev, queue, list);
        const auto buffer_bytes = h->read_back(output, sizeof(kWord));
        u32 seen = 0;
        std::memcpy(&seen, buffer_bytes.data(), sizeof(seen));
        EXPECT_EQ(seen, kWord);
        (void)h->com(buffer, ResourceSlot::Unmap, {{0}, {0}});

        struct TextureCase { u32 format; u16 depth; };
        const std::array textures{
            TextureCase{DXGI_FORMAT_R16G16B16A16_FLOAT, 1},
            TextureCase{DXGI_FORMAT_R16G16B16A16_FLOAT, 4},
            TextureCase{DXGI_FORMAT_BC1_UNORM, 1},
        };
        for (const auto& [format, depth] : textures) {
            SCOPED_TRACE(format);
            SCOPED_TRACE(depth);
            const bool compressed = format == DXGI_FORMAT_BC1_UNORM;
            const u32 rows = compressed ? kHeight / 4 : kHeight;
            const u32 row_bytes = compressed ? (kWidth / 4) * 8 : kWidth * 8;
            const u32 row_pitch = row_bytes + 16;
            const u32 slice_pitch = row_pitch * rows + 16;
            h->zero(kDesc2, rd.size);
            h->w32(kDesc2 + rd.Dimension, depth == 1
                ? D3D12_RESOURCE_DIMENSION_TEXTURE2D
                : D3D12_RESOURCE_DIMENSION_TEXTURE3D);
            h->w64(kDesc2 + rd.Width, kWidth);
            h->w32(kDesc2 + rd.Height, kHeight);
            ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, depth).is_ok());
            ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
            h->w32(kDesc2 + rd.Format, format);
            h->w32(kDesc2 + rd.SampleDesc_Count, 1);
            h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
            h->w32(kDesc2 + rd.Flags,
                   compressed ? 0u : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

            ASSERT_EQ(h->com(dev, DeviceSlot::GetResourceAllocationInfo,
                             {{kOut2}, {0}, {1}, {kDesc2}}), kOut2);
            const u64 allocated = h->memory.read_u64(kOut2).value();
            EXPECT_EQ(h->memory.read_u64(kOut2 + sizeof(u64)).value(), kPlacement);
            ASSERT_GT(allocated, 0u);
            ASSERT_LE(allocated, 2 * kPlacement);
            const u64 offset = kHeapBytes - allocated;
            EXPECT_EQ(place(offset + 1), E_INVALIDARG);
            EXPECT_EQ(h->read_ptr(kOut), 0u);
            EXPECT_EQ(place(kHeapBytes), E_INVALIDARG);
            EXPECT_EQ(h->read_ptr(kOut), 0u);

            const GuestAddr texture = h->made(place(offset));
            ASSERT_NE(texture, 0u);
            h->write_ptr(kOut2, 0);
            EXPECT_EQ(h->com(texture, ResourceSlot::Map, {{0}, {0}, {kOut2}}),
                      E_INVALIDARG);
            EXPECT_EQ(h->read_ptr(kOut2), 0u);
            ASSERT_EQ(h->com(texture, ResourceSlot::Map, {{0}, {0}, {0}}), S_OK);
            std::vector<u8> source(slice_pitch * depth, 0xA7);
            std::vector<u8> readback(source.size(), 0x5A);
            auto expected = readback;
            for (u32 z = 0; z < depth; ++z) {
                for (u32 y = 0; y < rows; ++y) {
                    const usize start = z * slice_pitch + y * row_pitch;
                    for (u32 byte = 0; byte < row_bytes; ++byte) {
                        const u8 value = static_cast<u8>(17 * z + 31 * y + byte);
                        source[start + byte] = expected[start + byte] = value;
                    }
                }
            }
            ASSERT_TRUE(h->memory.write_bytes(kSource, source.data(), source.size()).is_ok());
            ASSERT_TRUE(h->memory.write_bytes(kDestination, readback.data(),
                                              readback.size()).is_ok());
            ASSERT_EQ(h->com(texture, ResourceSlot::WriteToSubresource,
                             {{0}, {0}, {kSource}, {row_pitch}, {slice_pitch}}), S_OK);
            ASSERT_EQ(h->com(texture, ResourceSlot::ReadFromSubresource,
                             {{kDestination}, {row_pitch}, {slice_pitch}, {0}, {0}}), S_OK);
            ASSERT_TRUE(h->memory.read_bytes(kDestination, readback.data(),
                                             readback.size()).is_ok());
            EXPECT_EQ(readback, expected);
            (void)h->com(texture, ResourceSlot::Unmap, {{0}, {0}});
            (void)h->com(texture, ResourceSlot::Release, {});
        }
    }
}

// DirectX Resource Heaps and the WARP placed-resource oracle both exclude
// multisample textures from opaque CPU access, even on a CPU-visible heap.
TEST_P(D3D12MetalTest, CpuVisiblePlacedMultisampleTextureRejectsCpuAccess) {
    constexpr u64 kAlignment = D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT;
    constexpr u32 kSamples = 4;
    constexpr u32 kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr GuestAddr kPayload = kData + 0x18000;
    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    const GuestAddr dev = h->device();
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, kAlignment);
    h->w64(kDesc + hd.Alignment, kAlignment);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_CUSTOM);
    h->w32(kDesc + hd.Properties_CPUPageProperty, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
    h->w32(kDesc + hd.Properties_MemoryPoolPreference, D3D12_MEMORY_POOL_L0);
    h->w32(kDesc + hd.Flags, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES);
    const GuestAddr heap = h->made(h->com(
        dev, DeviceSlot::CreateHeap, {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
    ASSERT_NE(heap, 0u);

    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE2D);
    h->w64(kDesc2 + rd.Width, 32);
    h->w32(kDesc2 + rd.Height, 8);
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.Format, kFormat);
    h->w32(kDesc2 + rd.SampleDesc_Count, kSamples);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    h->w32(kDesc2 + rd.Flags, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr texture = h->made(h->com(
        dev, DeviceSlot::CreatePlacedResource,
        {{heap}, Harness::wide(0), {kDesc2}, {D3D12_RESOURCE_STATE_COMMON}, {0},
         {h->iid(IID_ID3D12RESOURCE)}, {kOut}}));
    ASSERT_NE(texture, 0u);

    h->write_ptr(kOut2, 0x1234);
    EXPECT_EQ(h->com(texture, ResourceSlot::Map, {{0}, {0}, {kOut2}}), E_INVALIDARG);
    EXPECT_EQ(h->read_ptr(kOut2), 0x1234u);
    EXPECT_EQ(h->com(texture, ResourceSlot::Map, {{0}, {0}, {0}}), E_INVALIDARG);
    EXPECT_EQ(h->com(texture, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {kPayload}, {128}, {1024}}), E_INVALIDARG);
    EXPECT_EQ(h->com(texture, ResourceSlot::ReadFromSubresource,
                     {{kPayload}, {128}, {1024}, {0}, {0}}), E_INVALIDARG);
}

// D3D11.3 Functional Specification 17.6 and Winoracle D3D12 PSOs: color
// works on RT0 only, missing components are undefined, and extra shader
// outputs do not matter if those RTV slots are unused.
TEST_P(D3D12MetalTest, DualSourceBlendUsesBothPixelOutputsOnOneRenderTarget) {
    using namespace d3d12_dual_source;
    constexpr u32 kExtent = 4;
    constexpr u32 kRowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr u32 kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr GuestAddr kPixelShader = kShader + 0x1000;
    constexpr GuestAddr kViewport = kData + 0x17000;
    constexpr GuestAddr kScissor = kData + 0x17040;
    constexpr GuestAddr kClear = kData + 0x17080;
    constexpr GuestAddr kRtv = kData + 0x170C0;
    constexpr GuestAddr kStream = kData + 0x17200;
    constexpr GuestAddr kStreamDesc = kData + 0x17600;

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature({}, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(
        dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_NE(root, 0u);
    ASSERT_TRUE(h->memory.write_bytes(kShader, fullscreen_vs, sizeof(fullscreen_vs))
                    .is_ok());
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& bt = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    const GuestAddr blend = kDesc + gl.BlendState_RenderTarget;
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(fullscreen_vs));
    h->w32(blend + bt.BlendEnable, 1);
    h->w32(blend + bt.SrcBlend, D3D12_BLEND_SRC1_COLOR);
    h->w32(blend + bt.DestBlend, D3D12_BLEND_INV_SRC1_COLOR);
    h->w32(blend + bt.BlendOp, D3D12_BLEND_OP_ADD);
    h->w32(blend + bt.SrcBlendAlpha, D3D12_BLEND_SRC1_ALPHA);
    h->w32(blend + bt.DestBlendAlpha, D3D12_BLEND_INV_SRC1_ALPHA);
    h->w32(blend + bt.BlendOpAlpha, D3D12_BLEND_OP_ADD);
    h->w32(blend + bt.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, ~0u);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, kFormat);
    h->w32(kDesc + gl.SampleDesc_Count, 1);

    const auto create_pso = [&](std::span<const u8> ps) {
        if (!ps.empty()) {
            EXPECT_TRUE(h->memory.write_bytes(kPixelShader, ps.data(), ps.size())
                            .is_ok());
        }
        h->write_ptr(kDesc + gl.PS_pShaderBytecode, ps.empty() ? 0 : kPixelShader);
        h->write_ptr(kDesc + gl.PS_BytecodeLength, ps.size());
        return h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                      {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}});
    };
    h->w32(kDesc + gl.NumRenderTargets, 2);
    h->w32(kDesc + gl.RTVFormats + sizeof(u32), kFormat);
    EXPECT_EQ(create_pso(two_sources_ps), E_INVALIDARG);
    EXPECT_EQ(h->read_ptr(kOut), 0u);
    h->w32(kDesc + gl.RTVFormats + sizeof(u32), DXGI_FORMAT_UNKNOWN);
    const GuestAddr dxbc_pso = h->made(create_pso(extra_output_ps));
    ASSERT_NE(dxbc_pso, 0u);
    h->w32(kDesc + gl.NumRenderTargets, 1);

    h->w32(blend + bt.BlendOp, D3D12_BLEND_OP_MAX);
    EXPECT_EQ(create_pso(two_sources_ps), E_INVALIDARG);
    h->w32(blend + bt.BlendOp, D3D12_BLEND_OP_ADD);
    for (const auto ps : {std::span<const u8>(first_source_ps),
                          std::span<const u8>(second_source_ps),
                          std::span<const u8>(third_only_ps),
                          std::span<const u8>(no_output_ps)}) {
        EXPECT_EQ(create_pso(ps), S_OK);
    }
    const GuestAddr no_ps = h->made(create_pso({}));
    ASSERT_NE(no_ps, 0u);

    // Exercise the stream creation path with the equivalent DXIL pixel shader.
    ASSERT_TRUE(h->memory.write_bytes(kPixelShader, two_sources_dxil,
                                      sizeof(two_sources_dxil)).is_ok());
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPixelShader);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(two_sources_dxil));
    h->zero(kStream, 0x400);
    const u32 pointer = h->ptr_size();
    const auto align = [](u32 offset, u32 alignment) {
        return (offset + alignment - 1) / alignment * alignment;
    };
    u32 cursor = 0;
    const auto reserve_subobject = [&](u32 type, u32 size, u32 alignment) {
        h->w32(kStream + cursor, type);
        const u32 data = align(cursor + sizeof(u32), alignment);
        cursor = align(data + size, pointer);
        return kStream + data;
    };
    const auto copy_subobject = [&](u32 type, u32 field, u32 size, u32 alignment) {
        std::vector<u8> bytes(size);
        ASSERT_TRUE(h->memory.read_bytes(kDesc + field, bytes.data(), size).is_ok());
        ASSERT_TRUE(h->memory.write_bytes(reserve_subobject(type, size, alignment),
                                          bytes.data(), size).is_ok());
    };
    copy_subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE,
                   gl.pRootSignature, pointer, pointer);
    const auto& bc = layout::D3D12_SHADER_BYTECODE[GetParam()];
    copy_subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, gl.VS, bc.size, pointer);
    copy_subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, gl.PS, bc.size, pointer);
    copy_subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, gl.BlendState,
                   layout::D3D12_BLEND_DESC[GetParam()].size, alignof(u32));
    copy_subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, gl.RasterizerState,
                   layout::D3D12_RASTERIZER_DESC[GetParam()].size, alignof(u32));
    copy_subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, gl.DepthStencilState,
                   layout::D3D12_DEPTH_STENCIL_DESC[GetParam()].size, alignof(u32));
    copy_subobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                   gl.PrimitiveTopologyType, sizeof(u32), alignof(u32));
    const auto& formats = layout::D3D12_RT_FORMAT_ARRAY[GetParam()];
    const GuestAddr rt_formats = reserve_subobject(
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS,
        formats.size, alignof(u32));
    h->w32(rt_formats + formats.RTFormats, kFormat);
    h->w32(rt_formats + formats.NumRenderTargets, 1);
    const auto& stream_desc = layout::D3D12_PIPELINE_STATE_STREAM_DESC[GetParam()];
    h->write_ptr(kStreamDesc + stream_desc.SizeInBytes, cursor);
    h->write_ptr(kStreamDesc + stream_desc.pPipelineStateSubobjectStream, kStream);
    const GuestAddr dxil_pso = h->made(h->com(
        dev, DeviceSlot::CreatePipelineState,
        {{kStreamDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(dxil_pso, 0u);

    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kExtent, kExtent, kFormat,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr output = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                       D3D12_RESOURCE_STATE_COPY_DEST,
                                       kExtent * kRowPitch);
    const u64 rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false));
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    h->write_ptr(kRtv, rtv);
    const auto& viewport = layout::D3D12_VIEWPORT[GetParam()];
    h->zero(kViewport, viewport.size);
    h->w32(kViewport + viewport.Width, std::bit_cast<u32>(float{kExtent}));
    h->w32(kViewport + viewport.Height, std::bit_cast<u32>(float{kExtent}));
    h->w32(kViewport + viewport.MaxDepth, std::bit_cast<u32>(1.f));
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->zero(kScissor, rect.size);
    h->w32(kScissor + rect.right, kExtent);
    h->w32(kScissor + rect.bottom, kExtent);
    const float clear[] = {0.f, 1.f, 1.f, 0.f};
    ASSERT_TRUE(h->memory.write_bytes(kClear, reinterpret_cast<const u8*>(clear),
                                      sizeof(clear)).is_ok());
    // source0 * source1 + destination * (1 - source1) = {.5,.75,.25,1}.
    constexpr std::array<u8, 4> kExpected{128, 191, 64, 255};
    constexpr std::array<u8, 4> kClearPixel{0, 255, 255, 0};
    for (const GuestAddr pso : {dxbc_pso, dxil_pso, no_ps}) {
        SCOPED_TRACE(pso == dxbc_pso ? "DXBC" : pso == dxil_pso ? "DXIL" : "no PS");
        const GuestAddr list = h->list(dev, pso);
        if (pso != dxbc_pso) {
            h->transition(list, color, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kViewport}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets, {{1}, {kRtv}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{3}, {1}, {0}, {0}});
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, output, color, kFormat, kExtent, kExtent);
        h->run(dev, queue, list);

        const auto pixels = h->read_back(output, kExtent * kRowPitch);
        for (u32 y = 0; y < kExtent; ++y) {
            for (u32 x = 0; x < kExtent; ++x) {
                std::array<u8, 4> pixel{};
                std::memcpy(pixel.data(), pixels.data() + y * kRowPitch + 4 * x,
                            pixel.size());
                EXPECT_EQ(pixel, pso == no_ps ? kClearPixel : kExpected)
                    << " at " << x << ", " << y;
            }
        }
    }
}

// Learn (WriteToSubresource / ReadFromSubresource): the box is in the
// subresource's own texels and an empty box copies nothing. Plane 0 of a
// depth-stencil format is an R32 row (D24 UNORM24 in the low 24 bits,
// measured a05 "D24S8": 0.5 -> 0x800000 and 1 -> 0xFFFFFF; D32 is the float
// bits) and plane 1 is the R8 stencil byte. NV12 plane 0 is the full-size
// luma byte and plane 1 is R8G8 at half size; P010/P016 luma is R16 and
// chroma is R16G16. A write of one plane leaves the other.
TEST_P(D3D12MetalTest, CpuSubresourceTransfersAddressablePlanes) {
    const GuestAddr dev = h->device();
    const GuestAddr src = kData + 0x18000;
    const GuestAddr dst = kData + 0x18200;
    const GuestAddr box_at = kData + 0x18400;
    auto put = [&](GuestAddr at, const void* bytes, usize n) {
        ASSERT_TRUE(h->memory.write_bytes(at, static_cast<const u8*>(bytes), n).is_ok());
    };
    auto take = [&](GuestAddr at, usize n) -> std::vector<u8> {
        std::vector<u8> out(n);
        EXPECT_TRUE(h->memory.read_bytes(at, out.data(), n).is_ok());
        return out;
    };
    auto write_box = [&](u32 left, u32 top, u32 right, u32 bottom) {
        const u32 box[6] = {left, top, 0, right, bottom, 1};
        put(box_at, box, sizeof(box));
    };
    auto write_sub = [&](GuestAddr tex, u32 sub, GuestAddr box, u32 pitch) {
        return h->com(tex, ResourceSlot::WriteToSubresource,
                      {{sub}, {box}, {src}, {pitch}, {0}});
    };
    auto read_sub = [&](GuestAddr tex, u32 sub, GuestAddr box, u32 pitch) {
        return h->com(tex, ResourceSlot::ReadFromSubresource,
                      {{dst}, {pitch}, {0}, {sub}, {box}});
    };
    auto u32_at = [](const std::vector<u8>& bytes, usize offset) {
        u32 v = 0;
        std::memcpy(&v, bytes.data() + offset, 4);
        return v;
    };

    // D24: depth UNORM24 and stencil are separate subresources (one mip, one
    // slice: subresource 0 is depth, 1 is stencil). Row pitch is wider than
    // the row so padding must be left alone.
    const GuestAddr d24 = h->cpu_texture(dev, DXGI_FORMAT_D24_UNORM_S8_UINT, 4, 4,
                                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    ASSERT_NE(d24, 0u);
    constexpr u32 kDepthPitch = 20;
    constexpr u32 kStencilPitch = 8;
    u8 depth_src[4 * kDepthPitch];
    std::memset(depth_src, 0xA5, sizeof(depth_src));
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            const u32 texel = 0x800000u;
            std::memcpy(depth_src + y * kDepthPitch + x * 4, &texel, 4);
        }
    }
    put(src, depth_src, sizeof(depth_src));
    ASSERT_EQ(write_sub(d24, 0, 0, kDepthPitch), S_OK);
    u8 stencil_src[4 * kStencilPitch];
    std::memset(stencil_src, 0xA5, sizeof(stencil_src));
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) stencil_src[y * kStencilPitch + x] = 0x5A;
    }
    put(src, stencil_src, sizeof(stencil_src));
    ASSERT_EQ(write_sub(d24, 1, 0, kStencilPitch), S_OK);

    std::vector<u8> depth_dst(sizeof(depth_src), 0xEE);
    put(dst, depth_dst.data(), depth_dst.size());
    ASSERT_EQ(read_sub(d24, 0, 0, kDepthPitch), S_OK);
    depth_dst = take(dst, sizeof(depth_src));
    std::vector<u8> stencil_dst(sizeof(stencil_src), 0xEE);
    put(dst, stencil_dst.data(), stencil_dst.size());
    ASSERT_EQ(read_sub(d24, 1, 0, kStencilPitch), S_OK);
    stencil_dst = take(dst, sizeof(stencil_src));
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            EXPECT_EQ(u32_at(depth_dst, y * kDepthPitch + x * 4), 0x800000u)
                << x << "," << y;
            EXPECT_EQ(stencil_dst[y * kStencilPitch + x], 0x5A) << x << "," << y;
        }
        EXPECT_EQ(u32_at(depth_dst, y * kDepthPitch + 16), 0xEEEEEEEEu) << y;
        EXPECT_EQ(u32_at(stencil_dst, y * kStencilPitch + 4), 0xEEEEEEEEu) << y;
    }

    // A one-texel depth write must not touch stencil or the other depth texels.
    const u32 one = 0xFFFFFFu;
    put(src, &one, 4);
    write_box(1, 2, 2, 3);
    ASSERT_EQ(write_sub(d24, 0, box_at, 4), S_OK);
    const u8 stencil_one = 0x22;
    put(src, &stencil_one, 1);
    write_box(3, 0, 4, 1);
    ASSERT_EQ(write_sub(d24, 1, box_at, 1), S_OK);
    put(dst, std::vector<u8>(sizeof(depth_src), 0xEE).data(), sizeof(depth_src));
    ASSERT_EQ(read_sub(d24, 0, 0, kDepthPitch), S_OK);
    depth_dst = take(dst, sizeof(depth_src));
    put(dst, std::vector<u8>(sizeof(stencil_src), 0xEE).data(), sizeof(stencil_src));
    ASSERT_EQ(read_sub(d24, 1, 0, kStencilPitch), S_OK);
    stencil_dst = take(dst, sizeof(stencil_src));
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            const u32 expect_depth = (x == 1 && y == 2) ? 0xFFFFFFu : 0x800000u;
            const u8 expect_stencil = (x == 3 && y == 0) ? 0x22 : 0x5A;
            EXPECT_EQ(u32_at(depth_dst, y * kDepthPitch + x * 4), expect_depth)
                << x << "," << y;
            EXPECT_EQ(stencil_dst[y * kStencilPitch + x], expect_stencil)
                << x << "," << y;
        }
    }
    write_box(0, 0, 0, 1);  // empty: right <= left
    ASSERT_EQ(write_sub(d24, 0, box_at, 4), S_OK);
    write_box(0, 0, 5, 1);  // past the plane
    ASSERT_EQ(write_sub(d24, 0, box_at, 4), E_INVALIDARG);
    const u32 still = u32_at(depth_dst, 0);
    put(dst, std::vector<u8>(4, 0).data(), 4);
    ASSERT_EQ(read_sub(d24, 0, 0, kDepthPitch), S_OK);
    EXPECT_EQ(u32_at(take(dst, 4), 0), still);

    // D32 plane 0 is the float itself, not UNORM24. 0.5f bits must survive.
    const GuestAddr d32 = h->cpu_texture(
        dev, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 2, 2,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    ASSERT_NE(d32, 0u);
    const u32 floats[4] = {0x3E800000u, 0x3F000000u, 0x3F400000u, 0x3F800000u};
    u8 d32_src[2 * 16];
    std::memset(d32_src, 0xA5, sizeof(d32_src));
    std::memcpy(d32_src + 0, floats + 0, 8);
    std::memcpy(d32_src + 16, floats + 2, 8);
    put(src, d32_src, sizeof(d32_src));
    ASSERT_EQ(write_sub(d32, 0, 0, 16), S_OK);
    const u8 d32_stencil[2 * 4] = {0x11, 0x22, 0xA5, 0xA5, 0x33, 0x44, 0xA5, 0xA5};
    put(src, d32_stencil, sizeof(d32_stencil));
    ASSERT_EQ(write_sub(d32, 1, 0, 4), S_OK);
    put(dst, std::vector<u8>(sizeof(d32_src), 0xEE).data(), sizeof(d32_src));
    ASSERT_EQ(read_sub(d32, 0, 0, 16), S_OK);
    const std::vector<u8> d32_back = take(dst, sizeof(d32_src));
    EXPECT_EQ(u32_at(d32_back, 0), 0x3E800000u);
    EXPECT_EQ(u32_at(d32_back, 4), 0x3F000000u);
    EXPECT_EQ(u32_at(d32_back, 16), 0x3F400000u);
    EXPECT_EQ(u32_at(d32_back, 20), 0x3F800000u);
    EXPECT_EQ(u32_at(d32_back, 8), 0xEEEEEEEEu);
    put(dst, std::vector<u8>(8, 0xEE).data(), 8);
    ASSERT_EQ(read_sub(d32, 1, 0, 4), S_OK);
    const std::vector<u8> d32_s = take(dst, 8);
    EXPECT_EQ(d32_s[0], 0x11);
    EXPECT_EQ(d32_s[1], 0x22);
    EXPECT_EQ(d32_s[4], 0x33);
    EXPECT_EQ(d32_s[5], 0x44);
    EXPECT_EQ(d32_s[2], 0xEE);

    // NV12 plane 0 is the full-size luma byte (Learn DXGI_FORMAT: Y -> R8).
    // Plane 1 is R8G8 at half size. A write of either plane leaves the other.
    const GuestAddr nv12 = h->cpu_texture(dev, DXGI_FORMAT_NV12, 4, 4, 0);
    ASSERT_NE(nv12, 0u);
    constexpr u32 kLumaPitch = 8;
    u8 luma[4 * kLumaPitch];
    std::memset(luma, 0xA5, sizeof(luma));
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            luma[y * kLumaPitch + x] = static_cast<u8>(0x10 + y * 4 + x);
        }
    }
    put(src, luma, sizeof(luma));
    ASSERT_EQ(write_sub(nv12, 0, 0, 3), E_INVALIDARG);  // pitch shorter than the row
    ASSERT_EQ(write_sub(nv12, 0, 0, kLumaPitch), S_OK);
    u8 chroma[2 * 8];
    std::memset(chroma, 0xA5, sizeof(chroma));
    const u8 chroma_texels[8] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    std::memcpy(chroma + 0, chroma_texels + 0, 4);
    std::memcpy(chroma + 8, chroma_texels + 4, 4);
    put(src, chroma, sizeof(chroma));
    ASSERT_EQ(write_sub(nv12, 1, 0, 8), S_OK);
    // The chroma write must not change luma, including the unread row padding.
    put(dst, std::vector<u8>(sizeof(luma), 0xEE).data(), sizeof(luma));
    ASSERT_EQ(read_sub(nv12, 0, 0, kLumaPitch), S_OK);
    std::vector<u8> luma_back = take(dst, sizeof(luma));
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            EXPECT_EQ(luma_back[y * kLumaPitch + x], static_cast<u8>(0x10 + y * 4 + x))
                << x << "," << y;
        }
        EXPECT_EQ(u32_at(luma_back, y * kLumaPitch + 4), 0xEEEEEEEEu) << y;
    }
    put(dst, std::vector<u8>(sizeof(chroma), 0xEE).data(), sizeof(chroma));
    ASSERT_EQ(read_sub(nv12, 1, 0, 8), S_OK);
    const std::vector<u8> chroma_back = take(dst, sizeof(chroma));
    EXPECT_EQ(chroma_back[0], 0x10);
    EXPECT_EQ(chroma_back[1], 0x20);
    EXPECT_EQ(chroma_back[2], 0x30);
    EXPECT_EQ(chroma_back[3], 0x40);
    EXPECT_EQ(chroma_back[8], 0x50);
    EXPECT_EQ(chroma_back[9], 0x60);
    EXPECT_EQ(chroma_back[10], 0x70);
    EXPECT_EQ(chroma_back[11], 0x80);
    EXPECT_EQ(chroma_back[4], 0xEE);
    const u8 luma_one = 0x7F;
    put(src, &luma_one, 1);
    write_box(1, 2, 2, 3);
    ASSERT_EQ(write_sub(nv12, 0, box_at, 1), S_OK);
    put(dst, std::vector<u8>(sizeof(chroma), 0xEE).data(), sizeof(chroma));
    ASSERT_EQ(read_sub(nv12, 1, 0, 8), S_OK);
    const std::vector<u8> chroma_after_luma = take(dst, sizeof(chroma));
    EXPECT_EQ(chroma_after_luma[0], 0x10);
    EXPECT_EQ(chroma_after_luma[8], 0x50);
    EXPECT_EQ(chroma_after_luma[4], 0xEE);
    put(dst, std::vector<u8>(sizeof(luma), 0xEE).data(), sizeof(luma));
    ASSERT_EQ(read_sub(nv12, 0, 0, kLumaPitch), S_OK);
    luma_back = take(dst, sizeof(luma));
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            const u8 expect = (x == 1 && y == 2) ? 0x7F : static_cast<u8>(0x10 + y * 4 + x);
            EXPECT_EQ(luma_back[y * kLumaPitch + x], expect) << x << "," << y;
        }
    }
    const u8 chroma_box[2] = {0xAB, 0xCD};
    put(src, chroma_box, 2);
    write_box(1, 1, 2, 2);
    ASSERT_EQ(write_sub(nv12, 1, box_at, 2), S_OK);
    put(dst, std::vector<u8>(2, 0).data(), 2);
    write_box(0, 0, 1, 1);
    ASSERT_EQ(read_sub(nv12, 1, box_at, 2), S_OK);
    EXPECT_EQ(take(dst, 2)[0], 0x10);
    EXPECT_EQ(take(dst, 2)[1], 0x20);
    write_box(1, 1, 2, 2);
    ASSERT_EQ(read_sub(nv12, 1, box_at, 2), S_OK);
    EXPECT_EQ(take(dst, 2)[0], 0xAB);
    EXPECT_EQ(take(dst, 2)[1], 0xCD);
    // The chroma box must not change the luma texel written above.
    put(dst, std::vector<u8>(1, 0).data(), 1);
    write_box(1, 2, 2, 3);
    ASSERT_EQ(read_sub(nv12, 0, box_at, 1), S_OK);
    EXPECT_EQ(take(dst, 1)[0], 0x7F);
    write_box(0, 0, 0, 1);  // empty: right <= left
    ASSERT_EQ(write_sub(nv12, 0, box_at, 1), S_OK);
    write_box(0, 0, 5, 1);  // past the luma plane
    ASSERT_EQ(write_sub(nv12, 0, box_at, 1), E_INVALIDARG);
    write_box(2, 0, 3, 1);  // inside luma, past the half-width chroma plane
    ASSERT_EQ(write_sub(nv12, 1, box_at, 2), E_INVALIDARG);
    ASSERT_EQ(write_sub(nv12, 0, box_at, 1), S_OK);

    // P010 / P016 luma is a 16-bit sample per texel (Learn: R16). Chroma is
    // one R16G16 texel per 2x2 block. Pitch padding and the other plane stay.
    u8 p010_luma[2 * 12];
    std::memset(p010_luma, 0xA5, sizeof(p010_luma));
    for (u32 i = 0; i < 8; ++i) p010_luma[i] = static_cast<u8>(0x80 + i);
    for (u32 i = 0; i < 8; ++i) p010_luma[12 + i] = static_cast<u8>(0x90 + i);
    const u8 p010_row[12] = {0x11, 0x11, 0x22, 0x22, 0x33, 0x33, 0x44, 0x44,
                             0xA5, 0xA5, 0xA5, 0xA5};
    for (const u32 format : {DXGI_FORMAT_P010, DXGI_FORMAT_P016}) {
        const GuestAddr tex = h->cpu_texture(dev, format, 4, 2, 0);
        ASSERT_NE(tex, 0u) << format;
        put(src, p010_luma, sizeof(p010_luma));
        ASSERT_EQ(write_sub(tex, 0, 0, 12), S_OK) << format;
        put(src, p010_row, sizeof(p010_row));
        ASSERT_EQ(write_sub(tex, 1, 0, 12), S_OK) << format;
        put(dst, std::vector<u8>(sizeof(p010_luma), 0xEE).data(), sizeof(p010_luma));
        ASSERT_EQ(read_sub(tex, 0, 0, 12), S_OK) << format;
        const std::vector<u8> luma_plane = take(dst, sizeof(p010_luma));
        for (u32 i = 0; i < 8; ++i) {
            EXPECT_EQ(luma_plane[i], p010_luma[i]) << format << " row0 " << i;
            EXPECT_EQ(luma_plane[12 + i], p010_luma[12 + i]) << format << " row1 " << i;
        }
        for (u32 i = 8; i < 12; ++i) {
            EXPECT_EQ(luma_plane[i], 0xEE) << format;
            EXPECT_EQ(luma_plane[12 + i], 0xEE) << format;
        }
        put(dst, std::vector<u8>(12, 0xEE).data(), 12);
        ASSERT_EQ(read_sub(tex, 1, 0, 12), S_OK) << format;
        const std::vector<u8> back = take(dst, 12);
        for (usize i = 0; i < 8; ++i) EXPECT_EQ(back[i], p010_row[i]) << format << " " << i;
        for (usize i = 8; i < 12; ++i) EXPECT_EQ(back[i], 0xEE) << format;
        const u8 luma_texel[2] = {0xAB, 0xCD};
        put(src, luma_texel, 2);
        write_box(1, 0, 2, 1);
        ASSERT_EQ(write_sub(tex, 0, box_at, 2), S_OK) << format;
        put(dst, std::vector<u8>(12, 0).data(), 12);
        ASSERT_EQ(read_sub(tex, 1, 0, 12), S_OK) << format;
        const std::vector<u8> chroma_kept = take(dst, 8);
        for (usize i = 0; i < 8; ++i) EXPECT_EQ(chroma_kept[i], p010_row[i]) << format;
        put(dst, std::vector<u8>(2, 0).data(), 2);
        write_box(0, 0, 1, 1);
        ASSERT_EQ(read_sub(tex, 0, box_at, 2), S_OK) << format;
        EXPECT_EQ(take(dst, 2)[0], 0x80) << format;
        EXPECT_EQ(take(dst, 2)[1], 0x81) << format;
        write_box(1, 0, 2, 1);
        ASSERT_EQ(read_sub(tex, 0, box_at, 2), S_OK) << format;
        EXPECT_EQ(take(dst, 2)[0], 0xAB) << format;
        EXPECT_EQ(take(dst, 2)[1], 0xCD) << format;
    }

    // CopyTextureRegion of plane 0 moves luma and leaves chroma. Plane 1
    // does the opposite. One mip, one slice: subresource 0 is luma, 1 is chroma.
    const GuestAddr queue = h->queue(dev);
    const GuestAddr copy_src = h->cpu_texture(dev, DXGI_FORMAT_NV12, 4, 4, 0);
    const GuestAddr copy_dst = h->cpu_texture(dev, DXGI_FORMAT_NV12, 4, 4, 0);
    ASSERT_NE(copy_src, 0u);
    ASSERT_NE(copy_dst, 0u);
    u8 src_luma[16];
    u8 dst_luma[16];
    for (u32 i = 0; i < 16; ++i) {
        src_luma[i] = static_cast<u8>(0xA0 + i);
        dst_luma[i] = 0x44;
    }
    put(src, src_luma, sizeof(src_luma));
    ASSERT_EQ(write_sub(copy_src, 0, 0, 4), S_OK);
    put(src, dst_luma, sizeof(dst_luma));
    ASSERT_EQ(write_sub(copy_dst, 0, 0, 4), S_OK);
    const u8 src_chroma[8] = {0x22, 0x33, 0x22, 0x33, 0x22, 0x33, 0x22, 0x33};
    const u8 dst_chroma[8] = {0x55, 0x66, 0x55, 0x66, 0x55, 0x66, 0x55, 0x66};
    put(src, src_chroma, sizeof(src_chroma));
    ASSERT_EQ(write_sub(copy_src, 1, 0, 4), S_OK);
    put(src, dst_chroma, sizeof(dst_chroma));
    ASSERT_EQ(write_sub(copy_dst, 1, 0, 4), S_OK);
    const GuestAddr list = h->list(dev);
    h->transition(list, copy_src, D3D12_RESOURCE_STATE_COMMON,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->transition(list, copy_dst, D3D12_RESOURCE_STATE_COMMON,
                  D3D12_RESOURCE_STATE_COPY_DEST);
    h->copy_subresource(list, copy_dst, 0, copy_src, 0);
    h->transition(list, copy_dst, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    const GuestAddr luma_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    const GuestAddr chroma_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                           D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    h->copy_to_footprint(list, luma_out, copy_dst, DXGI_FORMAT_R8_TYPELESS, 4, 4, 0);
    h->copy_to_footprint(list, chroma_out, copy_dst, DXGI_FORMAT_R8G8_TYPELESS, 2, 2, 1);
    h->run(dev, queue, list);
    const std::vector<u8> copied_luma = h->read_back(luma_out, 1024);
    const std::vector<u8> copied_chroma = h->read_back(chroma_out, 1024);
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            EXPECT_EQ(copied_luma[y * 256u + x], src_luma[y * 4 + x]) << x << "," << y;
        }
    }
    for (u32 i = 0; i < 4; ++i) {
        EXPECT_EQ(copied_chroma[i], dst_chroma[i]) << i;
        EXPECT_EQ(copied_chroma[256u + i], dst_chroma[4 + i]) << i;
    }
    put(dst, std::vector<u8>(16, 0).data(), 16);
    ASSERT_EQ(read_sub(copy_dst, 0, 0, 4), S_OK);
    EXPECT_EQ(take(dst, 16), std::vector<u8>(src_luma, src_luma + 16));
    put(dst, std::vector<u8>(8, 0).data(), 8);
    ASSERT_EQ(read_sub(copy_dst, 1, 0, 4), S_OK);
    EXPECT_EQ(take(dst, 8), std::vector<u8>(dst_chroma, dst_chroma + 8));

    const GuestAddr list2 = h->list(dev);
    h->transition(list2, copy_dst, D3D12_RESOURCE_STATE_COPY_SOURCE,
                  D3D12_RESOURCE_STATE_COPY_DEST);
    h->copy_subresource(list2, copy_dst, 1, copy_src, 1);
    h->transition(list2, copy_dst, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    const GuestAddr luma_out2 = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    const GuestAddr chroma_out2 = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST, 4096);
    h->copy_to_footprint(list2, luma_out2, copy_dst, DXGI_FORMAT_R8_TYPELESS, 4, 4, 0);
    h->copy_to_footprint(list2, chroma_out2, copy_dst, DXGI_FORMAT_R8G8_TYPELESS, 2, 2, 1);
    h->run(dev, queue, list2);
    const std::vector<u8> luma_after = h->read_back(luma_out2, 1024);
    const std::vector<u8> chroma_after = h->read_back(chroma_out2, 1024);
    EXPECT_EQ(luma_after[0], src_luma[0]);
    EXPECT_EQ(luma_after[3 * 256u + 3], src_luma[15]);
    for (u32 i = 0; i < 4; ++i) {
        EXPECT_EQ(chroma_after[i], src_chroma[i]) << i;
        EXPECT_EQ(chroma_after[256u + i], src_chroma[4 + i]) << i;
    }
}

// Learn (D3D12_SHADER_COMPONENT_MAPPING) on a Texture3D SRV. The volume and
// the mappings are d3d12_a03_descriptors_probe.c s_tex3d; the expected words
// are that probe's tex3d lines on WARP (tests/oracle_data/
// d3d12_a03_descriptors_probe.expected), not a Vitreo run.
// Slice 0 is (1, 2, 4, 8) and slice 1 is (16, 32, 64, 128), RGBA32F.
// wzyx is memory components 3,2,1,0. gr01 is component 1, component 0,
// force 0, force 1 (1.0f on a float format). Dimensions are not remapped.
TEST_P(D3D12MetalTest, Texture3DShaderResourceViewAppliesComponentMapping) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv_range;
    srv_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.num_descriptors = 1;
    RootDescriptorRange uav_range;
    uav_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.num_descriptors = 1;
    uav_range.offset_in_descriptors_from_table_start =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    table.ranges = {srv_range, uav_range};
    rs.parameters = {table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    ASSERT_TRUE(h->memory
                    .write_bytes(kShader, g_sh_cs_tex3d, sizeof(g_sh_cs_tex3d))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_tex3d));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const auto& hp = layout::D3D12_HEAP_PROPERTIES[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc, hp.size);
    h->zero(kDesc2, rd.size);
    h->w32(kDesc + hp.Type, D3D12_HEAP_TYPE_CUSTOM);
    h->w32(kDesc + hp.CPUPageProperty, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
    h->w32(kDesc + hp.MemoryPoolPreference, D3D12_MEMORY_POOL_L0);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    h->w64(kDesc2 + rd.Width, 1);
    h->w32(kDesc2 + rd.Height, 1);
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 2).is_ok());
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    const GuestAddr volume =
        h->made(h->com(dev, DeviceSlot::CreateCommittedResource,
                       {{kDesc},
                        {0},
                        {kDesc2},
                        {D3D12_RESOURCE_STATE_COMMON},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));
    const float texels[8] = {1.f, 2.f, 4.f, 8.f, 16.f, 32.f, 64.f, 128.f};
    const GuestAddr src = kData + 0x18000;
    ASSERT_TRUE(h->memory
                    .write_bytes(src, reinterpret_cast<const u8*>(texels),
                                 sizeof(texels))
                    .is_ok());
    ASSERT_EQ(h->com(volume, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {src}, {16}, {16}}),
              S_OK);

    const GuestAddr data =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);
    const u64 srv_cpu = h->cpu_start(heap);
    const u64 uav_cpu = srv_cpu + increment;

    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_UNKNOWN);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 16);
    h->w32(kDesc + ul.Buffer_StructureByteStride, 16);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {uav_cpu}});

    const auto encode = [](u32 s0, u32 s1, u32 s2, u32 s3) {
        return (s0 & D3D12_SHADER_COMPONENT_MAPPING_MASK) |
               ((s1 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << D3D12_SHADER_COMPONENT_MAPPING_SHIFT) |
               ((s2 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * 2)) |
               ((s3 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * 3)) |
               D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;
    };
    struct Case {
        const char* name;
        bool null_desc;
        u32 mapping;
        u32 dims[4];
        u32 slice0[4];
        u32 slice1[4];
    };
    const Case cases[] = {
        {"NULL-desc", true, 0, {1, 1, 2, 1},
         {0x3f800000u, 0x40000000u, 0x40800000u, 0x41000000u},
         {0x41800000u, 0x42000000u, 0x42800000u, 0x43000000u}},
        {"identity", false, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
         {1, 1, 2, 1},
         {0x3f800000u, 0x40000000u, 0x40800000u, 0x41000000u},
         {0x41800000u, 0x42000000u, 0x42800000u, 0x43000000u}},
        {"wzyx", false, encode(3, 2, 1, 0), {1, 1, 2, 1},
         {0x41000000u, 0x40800000u, 0x40000000u, 0x3f800000u},
         {0x43000000u, 0x42800000u, 0x42000000u, 0x41800000u}},
        {"gr01", false, encode(1, 0, 4, 5), {1, 1, 2, 1},
         {0x40000000u, 0x3f800000u, 0x00000000u, 0x3f800000u},
         {0x42000000u, 0x41800000u, 0x00000000u, 0x3f800000u}},
    };

    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    bool uav_is_copy_source = false;
    for (const Case& c : cases) {
        if (c.null_desc) {
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{volume}, {0}, {srv_cpu}});
        } else {
            h->zero(kDesc, sl.size);
            h->w32(kDesc + sl.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
            h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE3D);
            h->w32(kDesc + sl.Shader4ComponentMapping, c.mapping);
            h->w32(kDesc + sl.Texture3D_MostDetailedMip, 0);
            h->w32(kDesc + sl.Texture3D_MipLevels, 1);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{volume}, {kDesc}, {srv_cpu}});
        }
        const GuestAddr list = h->list(dev, pso);
        if (!uav_is_copy_source) {
            h->transition(list, volume, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        } else {
            h->transition(list, data, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature,
                     {{root}});
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps,
                     {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(heap))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                      Harness::wide(48)});
        h->run(dev, queue, list);
        uav_is_copy_source = true;

        const std::vector<u8> out = h->read_back(readback, 48);
        u32 words[12] = {};
        for (int i = 0; i < 12; ++i) {
            std::memcpy(words + i, out.data() + static_cast<usize>(i) * 4u, 4);
        }
        for (int i = 0; i < 4; ++i) {
            EXPECT_EQ(words[i], c.dims[i]) << c.name << " dim " << i;
            EXPECT_EQ(words[4 + i], c.slice0[i]) << c.name << " slice0 " << i;
            EXPECT_EQ(words[8 + i], c.slice1[i]) << c.name << " slice1 " << i;
        }
    }
}

// D3D12_FORMAT_SUPPORT1_TEXTURE3D of B8G8R8X8 (d3d12_a41_format_sweep, WARP
// and RTX: s1 bit 0x40): a volume of it reads alpha 1 (DXGI_FORMAT "X8"),
// also through a component mapping that selects alpha.
TEST_P(D3D12MetalTest, Texture3DOfB8G8R8X8ReadsOpaqueAlpha) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv_range;
    srv_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.num_descriptors = 1;
    RootDescriptorRange uav_range;
    uav_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.num_descriptors = 1;
    uav_range.offset_in_descriptors_from_table_start =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    table.ranges = {srv_range, uav_range};
    rs.parameters = {table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    ASSERT_TRUE(h->memory
                    .write_bytes(kShader, g_sh_cs_tex3d, sizeof(g_sh_cs_tex3d))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_tex3d));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const auto& hp = layout::D3D12_HEAP_PROPERTIES[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc, hp.size);
    h->zero(kDesc2, rd.size);
    h->w32(kDesc + hp.Type, D3D12_HEAP_TYPE_CUSTOM);
    h->w32(kDesc + hp.CPUPageProperty, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
    h->w32(kDesc + hp.MemoryPoolPreference, D3D12_MEMORY_POOL_L0);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    h->w64(kDesc2 + rd.Width, 1);
    h->w32(kDesc2 + rd.Height, 1);
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 2).is_ok());
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.Format, DXGI_FORMAT_B8G8R8X8_UNORM);
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    const GuestAddr volume =
        h->made(h->com(dev, DeviceSlot::CreateCommittedResource,
                       {{kDesc},
                        {0},
                        {kDesc2},
                        {D3D12_RESOURCE_STATE_COMMON},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));
    // B, G, R, X per texel; X is never read.
    const u8 texels[8] = {0x10, 0x20, 0x30, 0x00, 0x40, 0x50, 0x60, 0x7f};
    const GuestAddr src = kData + 0x18000;
    ASSERT_TRUE(h->memory.write_bytes(src, texels, sizeof(texels)).is_ok());
    ASSERT_EQ(h->com(volume, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {src}, {4}, {4}}),
              S_OK);

    const GuestAddr data =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);
    const u64 srv_cpu = h->cpu_start(heap);
    const u64 uav_cpu = srv_cpu + increment;

    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_UNKNOWN);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 16);
    h->w32(kDesc + ul.Buffer_StructureByteStride, 16);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {uav_cpu}});

    const auto encode = [](u32 s0, u32 s1, u32 s2, u32 s3) {
        return (s0 & D3D12_SHADER_COMPONENT_MAPPING_MASK) |
               ((s1 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << D3D12_SHADER_COMPONENT_MAPPING_SHIFT) |
               ((s2 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * 2)) |
               ((s3 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * 3)) |
               D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;
    };
    struct Case {
        const char* name;
        bool null_desc;
        u32 mapping;
        u32 dims[4];
        u32 slice0[4];
        u32 slice1[4];
    };
    const u32 one = 0x3f800000u;
    const Case cases[] = {
        {"NULL-desc", true, 0, {1, 1, 2, 1},
         {std::bit_cast<u32>(48.0f / 255.0f), std::bit_cast<u32>(32.0f / 255.0f), std::bit_cast<u32>(16.0f / 255.0f), one}, {std::bit_cast<u32>(96.0f / 255.0f), std::bit_cast<u32>(80.0f / 255.0f), std::bit_cast<u32>(64.0f / 255.0f), one}},
        {"wzyx", false, encode(3, 2, 1, 0), {1, 1, 2, 1},
         {one, std::bit_cast<u32>(16.0f / 255.0f), std::bit_cast<u32>(32.0f / 255.0f), std::bit_cast<u32>(48.0f / 255.0f)}, {one, std::bit_cast<u32>(64.0f / 255.0f), std::bit_cast<u32>(80.0f / 255.0f), std::bit_cast<u32>(96.0f / 255.0f)}},
    };

    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    bool uav_is_copy_source = false;
    for (const Case& c : cases) {
        if (c.null_desc) {
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{volume}, {0}, {srv_cpu}});
        } else {
            h->zero(kDesc, sl.size);
            h->w32(kDesc + sl.Format, DXGI_FORMAT_B8G8R8X8_UNORM);
            h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE3D);
            h->w32(kDesc + sl.Shader4ComponentMapping, c.mapping);
            h->w32(kDesc + sl.Texture3D_MostDetailedMip, 0);
            h->w32(kDesc + sl.Texture3D_MipLevels, 1);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{volume}, {kDesc}, {srv_cpu}});
        }
        const GuestAddr list = h->list(dev, pso);
        if (!uav_is_copy_source) {
            h->transition(list, volume, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        } else {
            h->transition(list, data, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature,
                     {{root}});
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps,
                     {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(heap))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                      Harness::wide(48)});
        h->run(dev, queue, list);
        uav_is_copy_source = true;

        const std::vector<u8> out = h->read_back(readback, 48);
        u32 words[12] = {};
        for (int i = 0; i < 12; ++i) {
            std::memcpy(words + i, out.data() + static_cast<usize>(i) * 4u, 4);
        }
        for (int i = 0; i < 4; ++i) {
            EXPECT_EQ(words[i], c.dims[i]) << c.name << " dim " << i;
            EXPECT_EQ(words[4 + i], c.slice0[i]) << c.name << " slice0 " << i;
            EXPECT_EQ(words[8 + i], c.slice1[i]) << c.name << " slice1 " << i;
        }
    }
}

// A block-compressed volume (BC1, D3D12_FORMAT_SUPPORT1_TEXTURE3D on every
// D3D12 adapter) reads its decoded texels: one 4x4 block per W slice, each
// a solid RGB565 colour (BC1: colour0 with every index 0).
TEST_P(D3D12MetalTest, Texture3DOfBc1ReadsDecodedTexels) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv_range;
    srv_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.num_descriptors = 1;
    RootDescriptorRange uav_range;
    uav_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.num_descriptors = 1;
    uav_range.offset_in_descriptors_from_table_start =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    table.ranges = {srv_range, uav_range};
    rs.parameters = {table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    ASSERT_TRUE(h->memory
                    .write_bytes(kShader, g_sh_cs_tex3d, sizeof(g_sh_cs_tex3d))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_tex3d));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const auto& hp = layout::D3D12_HEAP_PROPERTIES[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc, hp.size);
    h->zero(kDesc2, rd.size);
    h->w32(kDesc + hp.Type, D3D12_HEAP_TYPE_CUSTOM);
    h->w32(kDesc + hp.CPUPageProperty, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
    h->w32(kDesc + hp.MemoryPoolPreference, D3D12_MEMORY_POOL_L0);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    h->w64(kDesc2 + rd.Width, 4);
    h->w32(kDesc2 + rd.Height, 4);
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 2).is_ok());
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.Format, 71u);  // DXGI_FORMAT_BC1_UNORM
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    const GuestAddr volume =
        h->made(h->com(dev, DeviceSlot::CreateCommittedResource,
                       {{kDesc},
                        {0},
                        {kDesc2},
                        {D3D12_RESOURCE_STATE_COMMON},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));
    // Slice 0: colour0 0xF800 (red), slice 1: 0x07E0 (green); colour1 0,
    // indices 0 (every texel colour0).
    const u8 blocks[16] = {0x00, 0xF8, 0x00, 0x00, 0, 0, 0, 0,
                           0xE0, 0x07, 0x00, 0x00, 0, 0, 0, 0};
    const GuestAddr src = kData + 0x18000;
    ASSERT_TRUE(h->memory.write_bytes(src, blocks, sizeof(blocks)).is_ok());
    ASSERT_EQ(h->com(volume, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {src}, {8}, {8}}),
              S_OK);

    const GuestAddr data =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);
    const u64 srv_cpu = h->cpu_start(heap);
    const u64 uav_cpu = srv_cpu + increment;

    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_UNKNOWN);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 16);
    h->w32(kDesc + ul.Buffer_StructureByteStride, 16);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {uav_cpu}});

    const auto encode = [](u32 s0, u32 s1, u32 s2, u32 s3) {
        return (s0 & D3D12_SHADER_COMPONENT_MAPPING_MASK) |
               ((s1 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << D3D12_SHADER_COMPONENT_MAPPING_SHIFT) |
               ((s2 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * 2)) |
               ((s3 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * 3)) |
               D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;
    };
    struct Case {
        const char* name;
        bool null_desc;
        u32 mapping;
        u32 dims[4];
        u32 slice0[4];
        u32 slice1[4];
    };
    const u32 one = 0x3f800000u;
    const u32 zero = 0;
    const Case cases[] = {
        {"NULL-desc", true, 0, {4, 4, 2, 1}, {one, zero, zero, one}, {zero, one, zero, one}},
    };

    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    bool uav_is_copy_source = false;
    for (const Case& c : cases) {
        if (c.null_desc) {
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{volume}, {0}, {srv_cpu}});
        } else {
            h->zero(kDesc, sl.size);
            h->w32(kDesc + sl.Format, DXGI_FORMAT_B8G8R8X8_UNORM);
            h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE3D);
            h->w32(kDesc + sl.Shader4ComponentMapping, c.mapping);
            h->w32(kDesc + sl.Texture3D_MostDetailedMip, 0);
            h->w32(kDesc + sl.Texture3D_MipLevels, 1);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{volume}, {kDesc}, {srv_cpu}});
        }
        const GuestAddr list = h->list(dev, pso);
        if (!uav_is_copy_source) {
            h->transition(list, volume, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        } else {
            h->transition(list, data, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature,
                     {{root}});
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps,
                     {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(heap))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                      Harness::wide(48)});
        h->run(dev, queue, list);
        uav_is_copy_source = true;

        const std::vector<u8> out = h->read_back(readback, 48);
        u32 words[12] = {};
        for (int i = 0; i < 12; ++i) {
            std::memcpy(words + i, out.data() + static_cast<usize>(i) * 4u, 4);
        }
        for (int i = 0; i < 4; ++i) {
            EXPECT_EQ(words[i], c.dims[i]) << c.name << " dim " << i;
            EXPECT_EQ(words[4 + i], c.slice0[i]) << c.name << " slice0 " << i;
            EXPECT_EQ(words[8 + i], c.slice1[i]) << c.name << " slice1 " << i;
        }
    }
}

// D3D12_FORMAT_SUPPORT1_TEXTURE3D of B4G4R4A4 (d3d12_a41_format_sweep, WARP
// and RTX: s1 bit 0x40): a volume of it reads R, G, B, A from bits 8-11,
// 4-7, 0-3, 12-15 (Learn DXGI_FORMAT: components named from the lowest
// bits, B first), although its storage is Metal ABGR4, also through a
// component mapping.
TEST_P(D3D12MetalTest, Texture3DOfB4G4R4A4ReadsDxgiComponents) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv_range;
    srv_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.num_descriptors = 1;
    RootDescriptorRange uav_range;
    uav_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.num_descriptors = 1;
    uav_range.offset_in_descriptors_from_table_start =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    table.ranges = {srv_range, uav_range};
    rs.parameters = {table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    ASSERT_TRUE(h->memory
                    .write_bytes(kShader, g_sh_cs_tex3d, sizeof(g_sh_cs_tex3d))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_tex3d));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const auto& hp = layout::D3D12_HEAP_PROPERTIES[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc, hp.size);
    h->zero(kDesc2, rd.size);
    h->w32(kDesc + hp.Type, D3D12_HEAP_TYPE_CUSTOM);
    h->w32(kDesc + hp.CPUPageProperty, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
    h->w32(kDesc + hp.MemoryPoolPreference, D3D12_MEMORY_POOL_L0);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    h->w64(kDesc2 + rd.Width, 1);
    h->w32(kDesc2 + rd.Height, 1);
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 2).is_ok());
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.Format, DXGI_FORMAT_B4G4R4A4_UNORM);
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    const GuestAddr volume =
        h->made(h->com(dev, DeviceSlot::CreateCommittedResource,
                       {{kDesc},
                        {0},
                        {kDesc2},
                        {D3D12_RESOURCE_STATE_COMMON},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));
    // 0xARGB nibbles per texel, B lowest: (R, G, B, A) = (3, 2, 1, 4) and
    // (7, 6, 5, 8).
    const u8 texels[4] = {0x21, 0x43, 0x65, 0x87};
    const GuestAddr src = kData + 0x18000;
    ASSERT_TRUE(h->memory.write_bytes(src, texels, sizeof(texels)).is_ok());
    ASSERT_EQ(h->com(volume, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {src}, {2}, {2}}),
              S_OK);

    const GuestAddr data =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);
    const u64 srv_cpu = h->cpu_start(heap);
    const u64 uav_cpu = srv_cpu + increment;

    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_UNKNOWN);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 16);
    h->w32(kDesc + ul.Buffer_StructureByteStride, 16);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {uav_cpu}});

    const auto encode = [](u32 s0, u32 s1, u32 s2, u32 s3) {
        return (s0 & D3D12_SHADER_COMPONENT_MAPPING_MASK) |
               ((s1 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << D3D12_SHADER_COMPONENT_MAPPING_SHIFT) |
               ((s2 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * 2)) |
               ((s3 & D3D12_SHADER_COMPONENT_MAPPING_MASK)
                << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * 3)) |
               D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;
    };
    struct Case {
        const char* name;
        bool null_desc;
        u32 mapping;
        u32 dims[4];
        u32 slice0[4];
        u32 slice1[4];
    };
    const u32 one = 0x3f800000u;
    const auto n = [](u32 v) { return std::bit_cast<u32>(static_cast<float>(v) / 15.0f); };
    const Case cases[] = {
        {"NULL-desc", true, 0, {1, 1, 2, 1}, {n(3), n(2), n(1), n(4)}, {n(7), n(6), n(5), n(8)}},
        {"wzyx", false, encode(3, 2, 1, 0), {1, 1, 2, 1},
         {n(4), n(1), n(2), n(3)}, {n(8), n(5), n(6), n(7)}},
        {"x01w", false, encode(0, 4, 5, 3), {1, 1, 2, 1},
         {n(3), 0u, one, n(4)}, {n(7), 0u, one, n(8)}},
    };

    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    bool uav_is_copy_source = false;
    for (const Case& c : cases) {
        if (c.null_desc) {
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{volume}, {0}, {srv_cpu}});
        } else {
            h->zero(kDesc, sl.size);
            h->w32(kDesc + sl.Format, DXGI_FORMAT_B4G4R4A4_UNORM);
            h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE3D);
            h->w32(kDesc + sl.Shader4ComponentMapping, c.mapping);
            h->w32(kDesc + sl.Texture3D_MostDetailedMip, 0);
            h->w32(kDesc + sl.Texture3D_MipLevels, 1);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{volume}, {kDesc}, {srv_cpu}});
        }
        const GuestAddr list = h->list(dev, pso);
        if (!uav_is_copy_source) {
            h->transition(list, volume, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        } else {
            h->transition(list, data, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature,
                     {{root}});
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps,
                     {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(heap))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                      Harness::wide(48)});
        h->run(dev, queue, list);
        uav_is_copy_source = true;

        const std::vector<u8> out = h->read_back(readback, 48);
        u32 words[12] = {};
        for (int i = 0; i < 12; ++i) {
            std::memcpy(words + i, out.data() + static_cast<usize>(i) * 4u, 4);
        }
        for (int i = 0; i < 4; ++i) {
            EXPECT_EQ(words[i], c.dims[i]) << c.name << " dim " << i;
            EXPECT_EQ(words[4 + i], c.slice0[i]) << c.name << " slice0 " << i;
            EXPECT_EQ(words[8 + i], c.slice1[i]) << c.name << " slice1 " << i;
        }
    }
}

// Learn (D3D12_BUFFER_UAV): FirstElement is a UINT64 element index. A raw
// view's element is 4 bytes (D3D12_BUFFER_UAV_FLAG_RAW, the same stride
// bind_view uses; a structured view uses StructureByteStride in that same
// product). Byte offset = placement + FirstElement * 4. Here the resource
// is a reserved buffer (no 4 GiB allocation: one mapped 64 KiB tile) and
// FirstElement is the element at 4 GiB plus 4, so the view starts at
// 4 GiB + 16, which is 16-byte aligned. cs_madd is v * 3 + 7 over that
// view (the same shader and constants as the table-UAV test). A truncated
// 32-bit offset would transform byte 16, and binding 0 would transform
// the start; the dwords at 4 GiB + 16 would stay the uploaded values.
TEST_P(D3D12MetalTest, RawViewAtFourGiBPlusAlignedElement) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.supports_tiled_resources()) {
        GTEST_SKIP() << "no placement sparse buffers";
    }
    constexpr u64 kFourGiB = 0x100000000ull;
    constexpr u64 kTile = 65536ull;
    constexpr u64 kExtraElements = 4ull;  // 16 bytes past 4 GiB
    constexpr u64 kByteOffset = kFourGiB + kExtraElements * 4ull;
    constexpr u64 kFirstElement = kFourGiB / 4ull + kExtraElements;
    constexpr u32 kDwords = 64u;
    constexpr u64 kWidth = kFourGiB + kTile;
    static_assert(kByteOffset == kFirstElement * 4ull);
    static_assert(kByteOffset + kDwords * 4ull <= kWidth);
    if (device.max_buffer_length() < kWidth) {
        GTEST_SKIP() << "Metal cannot address a buffer past 4 GiB";
    }

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter constants;
    constants.parameter_type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.num_32bit_values = 4;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav.base_shader_register = 2;
    table.ranges.push_back(uav);
    rs.parameters = {constants, table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    ASSERT_TRUE(h->memory.write_bytes(kShader, g_sh_cs_madd, sizeof(g_sh_cs_madd))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_madd));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
    h->w64(kDesc2 + rd.Width, kWidth);
    h->w32(kDesc2 + rd.Height, 1);
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    h->w32(kDesc2 + rd.Flags, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr data =
        h->made(h->com(dev, DeviceSlot::CreateReservedResource,
                       {{kDesc2},
                        {D3D12_RESOURCE_STATE_COPY_DEST},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));

    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, kTile);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
    const GuestAddr heap_mem =
        h->made(h->com(dev, DeviceSlot::CreateHeap,
                       {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));

    constexpr GuestAddr kCoord = kData + 0x16000;
    constexpr GuestAddr kRegion = kData + 0x16040;
    constexpr GuestAddr kFlag = kData + 0x16080;
    constexpr GuestAddr kHeapOff = kData + 0x160C0;
    h->w32(kCoord + 0, static_cast<u32>(kFourGiB / kTile));
    h->w32(kCoord + 4, 0);
    h->w32(kCoord + 8, 0);
    h->w32(kCoord + 12, 0);
    h->w32(kRegion + 0, 1);
    h->w32(kRegion + 4, 0);
    h->w32(kRegion + 8, 0);
    h->w32(kRegion + 12, 0);
    h->w32(kFlag, D3D12_TILE_RANGE_FLAG_NONE);
    h->w32(kHeapOff, 0);
    EXPECT_EQ(h->com(queue, CommandQueueSlot::UpdateTileMappings,
                     {{data},
                      {1},
                      {kCoord},
                      {kRegion},
                      {heap_mem},
                      {1},
                      {kFlag},
                      {kHeapOff},
                      {0},
                      {D3D12_TILE_MAPPING_FLAG_NONE}}),
              0u);

    const GuestAddr upload = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
        kDwords * 4u);
    const GuestAddr readback = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        kDwords * 4u);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 i = 0; i < kDwords; ++i) h->w32(mapped + i * 4u, i);
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

    const GuestAddr descriptors =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w64(kDesc + ul.Buffer_FirstElement, kFirstElement);
    h->w32(kDesc + ul.Buffer_NumElements, kDwords);
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {h->cpu_start(descriptors)}});

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{data}, Harness::wide(kByteOffset), {upload}, Harness::wide(0),
                  Harness::wide(kDwords * 4u)});
    h->transition(list, data, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    h->write_ptr(kArray, descriptors);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    h->w32(kOut2, 3);
    h->w32(kOut2 + 4, 7);
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRoot32BitConstants,
                 {{0}, {2}, {kOut2}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{1}, Harness::wide(h->gpu_start(descriptors))});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {data}, Harness::wide(kByteOffset),
                  Harness::wide(kDwords * 4u)});
    h->run(dev, queue, list);

    const std::vector<u8> out = h->read_back(readback, kDwords * 4u);
    for (u32 i = 0; i < kDwords; ++i) {
        u32 v = 0;
        std::memcpy(&v, out.data() + i * 4u, 4);
        EXPECT_EQ(v, i * 3u + 7u) << "dword " << i;
    }
}

// Reserved Texture2D on Metal placement sparse memory, packed tail. Spec
// (D3D11.3 5.9.2.8.5, Learn D3D12_TILED_RESOURCES_TIER_2): mips of at least
// one standard tile in every dimension are never packed, the packed mips
// follow them, and once a slice's packed tiles are mapped its packed mips
// hold data. A NULL tile reads back zeros through CopyTiles (5.9.4.1). A
// 256x256 RGBA8 chain (128 tile): mips 0 and 1 are standard; mip 2 (64x64)
// is written and read back through the tail.
TEST_P(D3D12MetalTest, ReservedTexturePackedTailHoldsItsMips) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.supports_tiled_resources()) {
        GTEST_SKIP() << "no placement sparse textures";
    }
    constexpr u64 kTile = 65536ull;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE2D);
    h->w64(kDesc2 + rd.Width, 256);
    h->w32(kDesc2 + rd.Height, 256);
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 0).is_ok());
    h->w32(kDesc2 + rd.Format, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE);
    const GuestAddr tiled =
        h->made(h->com(dev, DeviceSlot::CreateReservedResource,
                       {{kDesc2},
                        {D3D12_RESOURCE_STATE_COPY_DEST},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));

    constexpr GuestAddr kTiles = kData + 0x16100;
    constexpr GuestAddr kPacked = kData + 0x16110;
    constexpr GuestAddr kShape = kData + 0x16120;
    h->com(dev, DeviceSlot::GetResourceTiling,
           {{tiled}, {kTiles}, {kPacked}, {kShape}, {0}, {0}, {0}});
    const u32 total = h->r32(kTiles);
    const u32 standard = h->memory.read_u8(kPacked).value();
    const u32 packed = h->memory.read_u8(kPacked + 1).value();
    const u32 packed_tiles = h->r32(kPacked + 4);
    const u32 packed_start = h->r32(kPacked + 8);
    EXPECT_EQ(h->r32(kShape), 128u);
    EXPECT_EQ(h->r32(kShape + 4), 128u);
    EXPECT_GE(standard, 2u);  // 256 and 128 fill the tile
    EXPECT_EQ(standard + packed, 9u);
    ASSERT_LE(standard, 2u) << "the test writes mip 2 through the packed tail";
    ASSERT_GE(packed_tiles, 1u);
    EXPECT_EQ(packed_start, 5u);  // 2x2 + 1 standard tiles
    EXPECT_EQ(total, packed_start + packed_tiles);

    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, total * kTile);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
    const GuestAddr heap_mem =
        h->made(h->com(dev, DeviceSlot::CreateHeap,
                       {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
    // Learn UpdateTileMappings: NULL coordinates and sizes are the whole
    // resource; one range of `total` heap tiles from 0.
    constexpr GuestAddr kFlag = kData + 0x16080;
    constexpr GuestAddr kHeapOff = kData + 0x160C0;
    constexpr GuestAddr kCount = kData + 0x160D0;
    h->w32(kFlag, D3D12_TILE_RANGE_FLAG_NONE);
    h->w32(kHeapOff, 0);
    h->w32(kCount, total);
    EXPECT_EQ(h->com(queue, CommandQueueSlot::UpdateTileMappings,
                     {{tiled}, {1}, {0}, {0}, {heap_mem}, {1}, {kFlag}, {kHeapOff},
                      {kCount}, {D3D12_TILE_MAPPING_FLAG_NONE}}),
              0u);

    constexpr u32 kMip = 64;
    constexpr u32 kPitch = kMip * 4;
    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, kPitch * kMip);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, kTile);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr src = h->read_ptr(kOut2);
    for (u32 i = 0; i < kMip * kMip; ++i) h->w32(src + i * 4u, 0x5A000000u | i);
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

    GuestAddr list = h->list(dev);
    {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[GetParam()];
        h->zero(kDesc, l.size);
        h->zero(kDesc2, l.size);
        h->write_ptr(kDesc + l.pResource, tiled);
        h->w32(kDesc + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        h->w32(kDesc + l.SubresourceIndex, 2);
        h->write_ptr(kDesc2 + l.pResource, upload);
        h->w32(kDesc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Format, DXGI_FORMAT_R8G8B8A8_UNORM);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Width, kMip);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Height, kMip);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Depth, 1);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_RowPitch, kPitch);
        (void)h->com(list, GraphicsCommandListSlot::CopyTextureRegion,
                     {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
    }
    h->transition(list, tiled, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, readback, tiled, DXGI_FORMAT_R8G8B8A8_UNORM, kMip, kMip, 2);
    h->run(dev, queue, list);
    {
        const std::vector<u8> out = h->read_back(readback, kPitch * kMip);
        u32 wrong = 0;
        for (u32 i = 0; i < kMip * kMip; ++i) {
            u32 v = 0;
            std::memcpy(&v, out.data() + i * 4u, 4);
            if (v != (0x5A000000u | i) && wrong++ < 4) {
                ADD_FAILURE() << "mip 2 texel " << i << " = 0x" << std::hex << v;
            }
        }
        EXPECT_EQ(wrong, 0u);
    }

    // NULL mip 0's tile (1, 0), then CopyTiles it to a buffer that holds a
    // pattern: the tile reads as zeros.
    constexpr GuestAddr kCoord = kData + 0x16000;
    constexpr GuestAddr kRegion = kData + 0x16040;
    h->w32(kCoord + 0, 1);
    h->w32(kCoord + 4, 0);
    h->w32(kCoord + 8, 0);
    h->w32(kCoord + 12, 0);
    h->w32(kRegion + 0, 1);
    h->w32(kRegion + 4, 0);
    h->w32(kRegion + 8, 0);
    h->w32(kRegion + 12, 0);
    h->w32(kFlag, D3D12_TILE_RANGE_FLAG_NULL);
    EXPECT_EQ(h->com(queue, CommandQueueSlot::UpdateTileMappings,
                     {{tiled}, {1}, {kCoord}, {kRegion}, {0}, {1}, {kFlag}, {0}, {0},
                      {D3D12_TILE_MAPPING_FLAG_NONE}}),
              0u);
    ASSERT_EQ(h->com(readback, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr host = h->read_ptr(kOut2);
    for (u32 i = 0; i < kTile / 4; ++i) h->w32(host + i * 4u, 0xABABABABu);
    (void)h->com(readback, ResourceSlot::Unmap, {{0}, {0}});
    list = h->list(dev);
    (void)h->com(list, GraphicsCommandListSlot::CopyTiles,
                 {{tiled},
                  {kCoord},
                  {kRegion},
                  {readback},
                  Harness::wide(0),
                  {D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER}});
    h->run(dev, queue, list);
    const std::vector<u8> zeros = h->read_back(readback, kTile);
    u32 nonzero = 0;
    for (u32 i = 0; i < kTile; ++i) nonzero += zeros[i] != 0 ? 1u : 0u;
    EXPECT_EQ(nonzero, 0u);
    EXPECT_EQ(h->com(dev, DeviceSlot::GetDeviceRemovedReason, {}), S_OK);
}

void append_dword(std::vector<u8>& out, u32 word) {
    for (unsigned byte = 0; byte < 4; ++byte) {
        out.push_back(static_cast<u8>((word >> (byte * 8)) & 0xFFu));
    }
}

/// cs_5_0 Buffer<float> t0 / RWByteAddressBuffer u0. One group of 64 threads
/// stores the bits of t0[SV_DispatchThreadID.x] at byte id*4. The tokens are
/// the SM5 forms the translator already decodes (dcl_resource dimension
/// BUFFER, ld, ishl, store_raw). R32_FLOAT's element is those bits.
std::vector<u8> compute_dxbc(std::vector<u32> words);

std::vector<u8> typed_r32_copy_shader() {
    std::vector<u32> words{
        0x00050050u, 0u,
        0x0100086Au,
        0x04000858u, 0x00107000u, 0u, 0x00005555u,
        0x0300009Du, 0x0011E000u, 0u,
        0x02000068u, 2u,
        0x0400009Bu, 64u, 1u, 1u,
        0x0600002Du, 0x00100012u, 0u, 0x00020E46u, 0x001070E4u, 0u,
        0x06000029u, 0x00100012u, 1u, 0x0002000Au, 0x00004001u, 2u,
        0x070000A6u, 0x0011E012u, 0u, 0x0010000Au, 1u, 0x00100006u, 0u,
        0x0100003Eu,
    };
    return compute_dxbc(words);
}

/// A DXBC container around shader-model 5 compute tokens @p words (word 1
/// is set to the token count), with empty ISGN / OSGN chunks.
std::vector<u8> compute_dxbc(std::vector<u32> words) {
    words[1] = static_cast<u32>(words.size());
    std::vector<u8> code;
    for (const u32 word : words) append_dword(code, word);
    // Empty ISGN / OSGN: count 0, name-table offset 8.
    const std::vector<u8> sig{0, 0, 0, 0, 8, 0, 0, 0};
    const std::array<std::pair<u32, std::vector<u8>>, 3> chunks{{
        {0x4E475349u, sig},
        {0x4E47534Fu, sig},
        {0x58454853u, code},
    }};
    u32 at = 32u + 4u * static_cast<u32>(chunks.size());
    std::vector<u32> offsets;
    for (const auto& chunk : chunks) {
        offsets.push_back(at);
        at += 8u + static_cast<u32>(chunk.second.size());
    }
    std::vector<u8> blob;
    append_dword(blob, 0x43425844u);
    for (int i = 0; i < 4; ++i) append_dword(blob, 0u);
    append_dword(blob, 1u);
    append_dword(blob, at);
    append_dword(blob, static_cast<u32>(chunks.size()));
    for (const u32 offset : offsets) append_dword(blob, offset);
    for (const auto& chunk : chunks) {
        append_dword(blob, chunk.first);
        append_dword(blob, static_cast<u32>(chunk.second.size()));
        blob.insert(blob.end(), chunk.second.begin(), chunk.second.end());
    }
    u8 hash[16]{};
    ::vitreo::graphics::dxbc_container_checksum(blob.data(), at, hash);
    std::memcpy(blob.data() + 4, hash, sizeof(hash));
    return blob;
}

// Learn (D3D12_BUFFER_SRV): FirstElement is a UINT64 element index.
// StructureByteStride 0 and DXGI_FORMAT_R32_FLOAT make a typed view whose
// element is 4 bytes, so element 0x40000000 is byte 4 GiB. The resource is
// a reserved buffer (one mapped 64 KiB tile, not a 4 GiB allocation). The
// compute shader loads that view and stores the element bits. A 32-bit
// product of the element index and the stride is 0, which would read the
// unmapped base and return zeros instead of the dwords written into the tile.
TEST_P(D3D12MetalTest, TypedViewAtFourGiB) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.supports_tiled_resources()) {
        GTEST_SKIP() << "no placement sparse buffers";
    }
    constexpr u64 kFourGiB = 0x100000000ull;
    constexpr u64 kTile = 65536ull;
    constexpr u64 kFirstElement = 0x40000000ull;
    constexpr u32 kElements = 64u;
    constexpr u64 kByteOffset = kFirstElement * 4ull;
    constexpr u64 kWidth = kFourGiB + kTile;
    static_assert(kByteOffset == kFourGiB);
    static_assert(kByteOffset + kElements * 4ull <= kWidth);
    if (device.max_buffer_length() < kWidth) {
        GTEST_SKIP() << "Metal cannot address a buffer past 4 GiB";
    }

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter srvs;
    srvs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv_range;
    srv_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.num_descriptors = 1;
    srv_range.base_shader_register = 0;
    srvs.ranges.push_back(srv_range);
    RootParameter uavs;
    uavs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav_range;
    uav_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.num_descriptors = 1;
    uav_range.base_shader_register = 0;
    uavs.ranges.push_back(uav_range);
    rs.parameters = {srvs, uavs};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    const std::vector<u8> shader = typed_r32_copy_shader();
    ASSERT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
    h->w64(kDesc2 + rd.Width, kWidth);
    h->w32(kDesc2 + rd.Height, 1);
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    const GuestAddr data =
        h->made(h->com(dev, DeviceSlot::CreateReservedResource,
                       {{kDesc2},
                        {D3D12_RESOURCE_STATE_COPY_DEST},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));

    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, kTile);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
    const GuestAddr heap_mem =
        h->made(h->com(dev, DeviceSlot::CreateHeap,
                       {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));

    constexpr GuestAddr kCoord = kData + 0x18000;
    constexpr GuestAddr kRegion = kData + 0x18040;
    constexpr GuestAddr kFlag = kData + 0x18080;
    constexpr GuestAddr kHeapOff = kData + 0x180C0;
    h->w32(kCoord + 0, static_cast<u32>(kFourGiB / kTile));
    h->w32(kCoord + 4, 0);
    h->w32(kCoord + 8, 0);
    h->w32(kCoord + 12, 0);
    h->w32(kRegion + 0, 1);
    h->w32(kRegion + 4, 0);
    h->w32(kRegion + 8, 0);
    h->w32(kRegion + 12, 0);
    h->w32(kFlag, D3D12_TILE_RANGE_FLAG_NONE);
    h->w32(kHeapOff, 0);
    EXPECT_EQ(h->com(queue, CommandQueueSlot::UpdateTileMappings,
                     {{data},
                      {1},
                      {kCoord},
                      {kRegion},
                      {heap_mem},
                      {1},
                      {kFlag},
                      {kHeapOff},
                      {0},
                      {D3D12_TILE_MAPPING_FLAG_NONE}}),
              0u);

    std::array<u32, kElements> written{};
    for (u32 i = 0; i < kElements; ++i) {
        const float value = static_cast<float>(i + 1u);
        std::memcpy(&written[i], &value, 4);
    }
    const GuestAddr upload = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
        kElements * 4u);
    const GuestAddr output = h->buffer(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
        kElements * 4u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        kElements * 4u);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 i = 0; i < kElements; ++i) h->w32(mapped + i * 4u, written[i]);
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

    const GuestAddr descriptors =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);
    const u64 srv_cpu = h->cpu_start(descriptors);
    const u64 uav_cpu = srv_cpu + increment;

    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    h->zero(kDesc, sl.size);
    h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_FLOAT);
    h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
    h->w32(kDesc + sl.Shader4ComponentMapping,
           D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    h->w64(kDesc + sl.Buffer_FirstElement, kFirstElement);
    h->w32(kDesc + sl.Buffer_NumElements, kElements);
    (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                 {{data}, {kDesc}, {srv_cpu}});

    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w64(kDesc + ul.Buffer_FirstElement, 0);
    h->w32(kDesc + ul.Buffer_NumElements, kElements);
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{output}, {0}, {kDesc}, {uav_cpu}});

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{data}, Harness::wide(kByteOffset), {upload}, Harness::wide(0),
                  Harness::wide(kElements * 4u)});
    h->transition(list, data, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    h->transition(list, output, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    h->write_ptr(kArray, descriptors);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{0}, Harness::wide(h->gpu_start(descriptors))});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{1}, Harness::wide(h->gpu_start(descriptors) + increment)});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    h->transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {output}, Harness::wide(0),
                  Harness::wide(kElements * 4u)});
    h->run(dev, queue, list);

    const std::vector<u8> out = h->read_back(readback, kElements * 4u);
    for (u32 i = 0; i < kElements; ++i) {
        u32 v = 0;
        std::memcpy(&v, out.data() + i * 4u, 4);
        EXPECT_EQ(v, written[i]) << "element " << i;
    }
}

/// ByteAddressBuffer t0 / RWByteAddressBuffer u0, 64 threads: u0 at id*4
/// gets t0's dword at id*4 (ishl, ld_raw, store_raw). @p sm51 emits the
/// shader model 5.1 forms (range declarations with a space, 2-D resource
/// operands), which the descriptor-table translation binds.
std::vector<u8> raw_copy_shader(bool sm51) {
    std::vector<u32> words{sm51 ? 0x00050051u : 0x00050050u, 0u, 0x0100086Au};
    const auto add = [&](std::initializer_list<u32> w) { words.insert(words.end(), w); };
    if (sm51) {
        add({0x060000A1u, 0x00307000u, 0u, 0u, 0u, 0u});  // dcl_resource_raw T0[0:0], space0
        add({0x0600009Du, 0x0031E000u, 0u, 0u, 0u, 0u});  // dcl_uav_raw U0[0:0], space0
    } else {
        add({0x030000A1u, 0x00107000u, 0u});  // dcl_resource_raw t0
        add({0x0300009Du, 0x0011E000u, 0u});  // dcl_uav_raw u0
    }
    add({0x02000068u, 2u});                                         // dcl_temps 2
    add({0x0400009Bu, 64u, 1u, 1u});                                // dcl_thread_group 64,1,1
    add({0x06000029u, 0x00100012u, 0u, 0x0002000Au, 0x00004001u, 2u});  // ishl r0.x, vThreadID.x, 2
    if (sm51) {
        add({0x080000A5u, 0x00100012u, 1u, 0x0010000Au, 0u, 0x00207006u, 0u, 0u});
        add({0x080000A6u, 0x0021E012u, 0u, 0u, 0x0010000Au, 0u, 0x00100006u, 1u});
    } else {
        add({0x070000A5u, 0x00100012u, 1u, 0x0010000Au, 0u, 0x00107006u, 0u});
        add({0x070000A6u, 0x0011E012u, 0u, 0x0010000Au, 0u, 0x00100006u, 1u});
    }
    add({0x0100003Eu});  // ret
    return compute_dxbc(words);
}

// A typed buffer view (DXGI_FORMAT_R32_UINT, StructureByteStride 0, no RAW
// flag) in a slot the shader declares ByteAddressBuffer / RWByteAddress-
// Buffer. D3D12 drivers read such a view as its memory: FirstElement and
// NumElements count R32_UINT elements, and a raw load past the view returns
// 0 (D3D11.3 functional spec, ld_raw: out-of-bounds reads return 0).
// Unreal Engine's tiled deferred passes read their tile lists
// this way; binding the view as a texture buffer instead read every tile
// index as 0 and shaded one tile.
TEST_P(D3D12MetalTest, TypedBufferViewInRawSlotReadsTheViewBytes) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    for (const auto [sm51, raw] : {std::pair{false, false}, std::pair{true, false},
                                   std::pair{true, true}}) {
        SCOPED_TRACE(raw ? "repeated raw cs_5_1" : sm51 ? "typed cs_5_1" : "typed cs_5_0");
        constexpr u32 kThreads = 64u;
        constexpr u32 kSourceElements = 80u;
        const u32 first_element = raw ? 4u : 5u;
        constexpr u32 kViewElements = 60u;  // threads 60..63 read past the view
        constexpr u32 kOutFirst = 2u;       // the UAV is typed too, offset

        const GuestAddr dev = h->device();
        const GuestAddr queue = h->queue(dev);

        RootSignatureDesc rs;
        RootParameter srvs;
        srvs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        RootDescriptorRange srv_range;
        srv_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.num_descriptors = 1;
        srvs.ranges.push_back(srv_range);
        RootParameter uavs;
        uavs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        RootDescriptorRange uav_range;
        uav_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav_range.num_descriptors = 1;
        uavs.ranges.push_back(uav_range);
        rs.parameters = {srvs, uavs};
        std::vector<u8> blob;
        std::string error;
        ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
            << error;
        ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
        const GuestAddr root =
            h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                           {{0}, {kBlob}, {blob.size()},
                            {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

        const std::vector<u8> shader = raw_copy_shader(sm51);
        ASSERT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
        const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
        h->zero(kDesc, cl.size);
        h->write_ptr(kDesc + cl.pRootSignature, root);
        h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
        h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
        const GuestAddr pso =
            h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                           {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

        const u32 out_bytes = (kOutFirst + kThreads) * 4u;
        const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                           D3D12_RESOURCE_STATE_GENERIC_READ,
                                           kSourceElements * 4u);
        const GuestAddr source = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                           D3D12_RESOURCE_STATE_COPY_DEST,
                                           kSourceElements * 4u);
        const GuestAddr output = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, out_bytes,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                             D3D12_RESOURCE_STATE_COPY_DEST, out_bytes);
        ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        const GuestAddr mapped = h->read_ptr(kOut2);
        for (u32 i = 0; i < kSourceElements; ++i) h->w32(mapped + i * 4u, 0xA0000000u + i);
        (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

        const GuestAddr descriptors =
            h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
        const u32 increment = static_cast<u32>(
            h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                   {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
        ASSERT_NE(increment, 0u);
        const u64 srv_cpu = h->cpu_start(descriptors);
        const u64 uav_cpu = srv_cpu + increment;
        const GuestAddr offline = raw
            ? h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false) : 0;
        const u64 srv_source = raw ? h->cpu_start(offline) : srv_cpu;

        const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
        const auto write_srv = [&](u32 first) {
            h->zero(kDesc, sl.size);
            h->w32(kDesc + sl.Format, raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT);
            h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
            h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
            h->w64(kDesc + sl.Buffer_FirstElement, first);
            h->w32(kDesc + sl.Buffer_NumElements, kViewElements);
            if (raw) h->w32(kDesc + sl.Buffer_Flags, D3D12_BUFFER_SRV_FLAG_RAW);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{source}, {kDesc}, {srv_source}});
        };
        write_srv(first_element);

        const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
        h->zero(kDesc, ul.size);
        h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_UINT);
        h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
        h->w64(kDesc + ul.Buffer_FirstElement, kOutFirst);
        h->w32(kDesc + ul.Buffer_NumElements, kThreads);
        (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                     {{output}, {0}, {kDesc}, {uav_cpu}});

        const GuestAddr list = h->list(dev, pso);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{source}, Harness::wide(0), {upload}, Harness::wide(0),
                      Harness::wide(kSourceElements * 4u)});
        h->transition(list, source, D3D12_RESOURCE_STATE_COPY_DEST,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        h->write_ptr(kArray, descriptors);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(descriptors))});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{1}, Harness::wide(h->gpu_start(descriptors) + increment)});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {output}, Harness::wide(0),
                      Harness::wide(out_bytes)});
        const auto check = [&](u32 first) {
            const std::vector<u8> out = h->read_back(readback, out_bytes);
            for (u32 i = 0; i < kThreads; ++i) {
                u32 v = 0;
                std::memcpy(&v, out.data() + (kOutFirst + i) * 4u, 4);
                const u32 want = i < kViewElements ? 0xA0000000u + first + i : 0u;
                EXPECT_EQ(v, want) << "thread " << i;
            }
            for (u32 i = 0; i < kOutFirst; ++i) {
                u32 v = 0;
                std::memcpy(&v, out.data() + i * 4u, 4);
                EXPECT_EQ(v, 0u) << "below the UAV's FirstElement, word " << i;
            }
        };
        if (!raw) {
            h->run(dev, queue, list);
            check(first_element);
            continue;
        }
        h->transition(list, source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                      D3D12_RESOURCE_STATE_COPY_DEST);
        h->transition(list, output, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        namespace fp = ::vitreo::graphics::frame_profile;
        const auto submit = [&](u32 first, u64 expected_resolves) {
            (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                         {{1}, {srv_cpu}, {srv_source}, {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
            const bool profile_was_enabled = fp::enabled();
            fp::set_enabled_for_testing(true);
            (void)fp::take();
            h->run_closed(dev, queue, list);
            const auto profile = fp::take();
            fp::set_enabled_for_testing(profile_was_enabled);
            EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)], expected_resolves);
            check(first);
        };
        const u64 repeat_resolves = switches::d3d12::d3d12_skip_repeated_buffer_srvs.enabled() ? 0u : 1u;
        submit(first_element, 2u);
        submit(first_element, repeat_resolves);
        write_srv(first_element + 4u);
        submit(first_element + 4u, 1u);
        submit(first_element + 4u, repeat_resolves);
    }
}

// A sampler makes this SM 5.0 shader use derived CBV side data rather than
// heap-window metadata. Each submission sees an after-Close descriptor copy.
TEST_P(D3D12MetalTest, ClosedListReadsRewrittenViewMetadataOnEachSubmission) {
    constexpr u32 slots = 3;
    constexpr std::array<u32, 8> values{100, 200, 300, 400, 500, 600, 700, 800};
    constexpr std::array<float, 4> color{8.f, 4.f, 2.f, 1.f};
    constexpr std::array<u32, 8> original{
        16, values[3], 4, values[1], 1, 1, std::bit_cast<u32>(color[0]), values[4]};
    constexpr std::array<u32, 8> rewritten{8, 0, 2, values[3], 0, 0, 0, 0};
    constexpr usize bytes = sizeof(original);
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = slots;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.ranges = {srv};
    RootParameter output;
    output.parameter_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
    StaticSampler sampler;
    sampler.filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.address_u = sampler.address_v = sampler.address_w = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.max_anisotropy = 1;
    sampler.comparison_func = D3D12_COMPARISON_FUNC_ALWAYS;
    RootSignatureDesc rs;
    rs.parameters = {table, output};
    rs.static_samplers = {sampler};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    ASSERT_TRUE(h->memory.write_bytes(kShader, binding_cs_copied_view_metadata,
                                     sizeof(binding_cs_copied_view_metadata)).is_ok());
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(binding_cs_copied_view_metadata));
    const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);

    const GuestAddr data = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                      D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(values));
    ASSERT_EQ(h->com(data, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
        reinterpret_cast<const u8*>(values.data()), sizeof(values)).is_ok());
    (void)h->com(data, ResourceSlot::Unmap, {{0}, {0}});
    const GuestAddr texture = h->cpu_texture(dev, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 0);
    ASSERT_NE(texture, 0u);
    const GuestAddr src = kData + 0x18000;
    ASSERT_TRUE(h->memory.write_bytes(src, reinterpret_cast<const u8*>(color.data()),
                                     sizeof(color)).is_ok());
    ASSERT_EQ(h->com(texture, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {src}, {sizeof(color)}, {sizeof(color)}}), S_OK);
    const GuestAddr init = h->list(dev, 0);
    h->transition(init, texture, D3D12_RESOURCE_STATE_COMMON,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    h->run(dev, queue, init);

    const GuestAddr online = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots, true);
    const GuestAddr offline = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * slots,
                                      false);
    const u64 stride = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                              {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    ASSERT_NE(stride, 0u);
    const u64 online_cpu = h->cpu_start(online);
    const u64 offline_cpu = h->cpu_start(offline);
    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    const auto write_sources = [&](u64 cpu, u32 count, u32 first, GuestAddr image) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_TYPELESS);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w32(kDesc + sl.Buffer_NumElements, count);
        h->w32(kDesc + sl.Buffer_Flags, D3D12_BUFFER_SRV_FLAG_RAW);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{data}, {kDesc}, {cpu}});
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_UINT);
        h->w64(kDesc + sl.Buffer_FirstElement, first);
        h->w32(kDesc + sl.Buffer_Flags, 0);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{data}, {kDesc}, {cpu + stride}});
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE2D);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w32(kDesc + sl.Texture2D_MipLevels, 1);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{image}, {kDesc}, {cpu + 2 * stride}});
    };
    write_sources(offline_cpu, 4, 1, texture);
    write_sources(offline_cpu + slots * stride, 2, 3, 0);

    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                        D3D12_RESOURCE_STATE_COPY_DEST, 2 * bytes);
    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    h->write_ptr(kArray, online);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{0}, Harness::wide(h->gpu_start(online))});
    for (u32 i = 0; i < 2; ++i) {
        const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootUnorderedAccessView,
                     {{1}, Harness::wide(h->gpu_va(out))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(i * bytes), {out}, Harness::wide(0),
                      Harness::wide(bytes)});
        h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);

    const auto submit = [&](u64 cpu, const auto& expected) {
        SCOPED_TRACE(cpu);
        (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                     {{slots}, {online_cpu}, {cpu}, {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
        namespace fp = ::vitreo::graphics::frame_profile;
        const bool profile_enabled = fp::enabled();
        fp::set_enabled_for_testing(true);
        (void)fp::take();
        h->run_closed(dev, queue, list);
        const auto profile = fp::take();
        fp::set_enabled_for_testing(profile_enabled);
        const bool reuse = switches::d3d12::d3d12_reuse_cbv_payloads.enabled();
        // Second dispatch reuses SRV/UAV sizes, SRV null flags, and SRV bias.
        EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::CbvPayloadUploadHits)],
                  reuse ? 4u : 0u);
        const auto result = h->read_back(readback, 2 * bytes);
        std::array<std::array<u32, 8>, 2> words{};
        std::memcpy(words.data(), result.data(), 2 * bytes);
        EXPECT_EQ(words[0], expected);
        EXPECT_EQ(words[1], expected);
    };
    submit(offline_cpu, original);
    submit(offline_cpu + slots * stride, rewritten);
    submit(offline_cpu, original);
}

/// cs_5_0 Buffer<float4> t0 / RWBuffer<uint> u0 / RWByteAddressBuffer u1,
/// 64 threads: InterlockedAdd(u0[id], 5, original); u1 at id*32 gets
/// original, and at id*32 + 16 the float4 t0[id]. Three more UAVs
/// store the same uint4 through different packed formats.
std::vector<u8> typed_raw_atomic_mapping_shader(u32 srv_return_types = 0x5555u) {
    return compute_dxbc({
        0x00050050u, 0u,
        0x0100086Au,
        0x04000858u, 0x00107000u, 0u, srv_return_types, // dcl_resource_buffer t0
        0x0400089Cu, 0x0011E000u, 0u, 0x00004444u,  // dcl_uav_typed_buffer u0 uint
        0x0300009Du, 0x0011E000u, 1u,               // dcl_uav_raw u1
        0x0400089Cu, 0x0011E000u, 2u, 0x00004444u,  // dcl_uav_typed_buffer u2 uint
        0x0400089Cu, 0x0011E000u, 3u, 0x00004444u,  // dcl_uav_typed_buffer u3 uint
        0x0400089Cu, 0x0011E000u, 4u, 0x00004444u,  // dcl_uav_typed_buffer u4 uint
        0x02000068u, 2u,
        0x0400009Bu, 64u, 1u, 1u,
        // imm_atomic_iadd r0.x, u0, vThreadID.xxxx, l(5)
        0x080000B4u, 0x00100012u, 0u, 0x0011E012u, 0u, 0x00020006u,
        0x00004001u, 5u,
        // ld r1.xyzw, vThreadID.xxxx, t0.xyzw
        0x0600002Du, 0x001000F2u, 1u, 0x00020006u, 0x00107E46u, 0u,
        // ishl r0.y, vThreadID.xxxx, l(5)
        0x06000029u, 0x00100022u, 0u, 0x00020006u, 0x00004001u, 5u,
        // store_raw u1.x, r0.y, r0.x
        0x070000A6u, 0x0011E012u, 1u, 0x00100556u, 0u, 0x00100006u, 0u,
        // iadd r0.z, r0.y, l(16)
        0x0700001Eu, 0x00100042u, 0u, 0x00100556u, 0u, 0x00004001u, 16u,
        // store_raw u1.xyzw, r0.z, r1.xyzw
        0x070000A6u, 0x0011E0F2u, 1u, 0x00100AA6u, 0u, 0x00100E46u, 1u,
        // store_uav_typed u2/u3/u4.xyzw, vThreadID, l(42,100,153,239)
        0x090000A4u, 0x0011E0F2u, 2u, 0x00020006u, 0x00004002u, 42u, 100u, 153u, 239u,
        0x090000A4u, 0x0011E0F2u, 3u, 0x00020006u, 0x00004002u, 42u, 100u, 153u, 239u,
        0x090000A4u, 0x0011E0F2u, 4u, 0x00020006u, 0x00004002u, 42u, 100u, 153u, 239u,
        0x0100003Eu,
    });
}

// A typed view of a reserved buffer has no texture here (Metal makes none
// of a placement sparse buffer), so both views below are read as raw
// memory.
// Learn (InterlockedAdd on RWBuffer<uint>, R32_UINT): the element gains the
// value and the original returns. Learn (D3D12_SHADER_COMPONENT_MAPPING):
// each returned component is the view's R, G, B, A or a forced 0 / 1;
// D3D11.3 3.2.3.3 decodes an n-bit UNORM code c as c / (2^n - 1).
TEST_P(D3D12MetalTest, RawTypedViewAtomicAndComponentMapping) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.supports_tiled_resources()) {
        GTEST_SKIP() << "no placement sparse buffers";
    }
    constexpr u64 kTile = 65536ull;
    constexpr u32 kElements = 64u;
    constexpr u32 kColorByte = 512u;
    constexpr u32 kPackedByte = 1024u;
    constexpr u32 kPackedElements = kElements - 3u;
    constexpr u32 kWideByte = 2064u;
    constexpr u32 kWideElements = kElements - 1u;
    constexpr u32 kWideStride = 16u;
    constexpr std::array<u32, 3> kStrides{4u, 2u, 1u};
    constexpr std::array<u32, 3> kFormats{
        DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8_UINT};
    constexpr u32 kPackedBytes = kElements * 7u;
    constexpr u32 kUploadBytes = kWideByte + kElements * kWideStride;
    constexpr u32 kOutBytes = kElements * 32u;
    // (A, 1, R, 0).
    constexpr u32 kMapping = 3u | (5u << 3) | (0u << 6) | (4u << 9) | (1u << 12);

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter srvs;
    srvs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv_range;
    srv_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.num_descriptors = 1;
    srvs.ranges.push_back(srv_range);
    RootParameter uavs;
    uavs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav_range;
    uav_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.num_descriptors = 5;
    uavs.ranges.push_back(uav_range);
    rs.parameters = {srvs, uavs};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    const std::vector<u8> shader = typed_raw_atomic_mapping_shader();
    ASSERT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
    h->w64(kDesc2 + rd.Width, kTile);
    h->w32(kDesc2 + rd.Height, 1);
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    h->w32(kDesc2 + rd.Flags, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr data =
        h->made(h->com(dev, DeviceSlot::CreateReservedResource,
                       {{kDesc2},
                        {D3D12_RESOURCE_STATE_COPY_DEST},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));
    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, kTile);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
    const GuestAddr heap_mem =
        h->made(h->com(dev, DeviceSlot::CreateHeap,
                       {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
    constexpr GuestAddr kCoord = kData + 0x18000;
    constexpr GuestAddr kRegion = kData + 0x18040;
    constexpr GuestAddr kFlag = kData + 0x18080;
    constexpr GuestAddr kHeapOff = kData + 0x180C0;
    for (u32 i = 0; i < 4; ++i) h->w32(kCoord + i * 4u, 0);
    h->w32(kRegion + 0, 1);
    for (u32 i = 1; i < 4; ++i) h->w32(kRegion + i * 4u, 0);
    h->w32(kFlag, D3D12_TILE_RANGE_FLAG_NONE);
    h->w32(kHeapOff, 0);
    (void)h->com(queue, CommandQueueSlot::UpdateTileMappings,
                 {{data}, {1}, {kCoord}, {kRegion}, {heap_mem}, {1}, {kFlag},
                  {kHeapOff}, {0}, {D3D12_TILE_MAPPING_FLAG_NONE}});

    const GuestAddr upload = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
        kUploadBytes);
    const GuestAddr output = h->buffer(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
        kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        kOutBytes + kElements * 4u + kPackedBytes);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    const auto wide_value = [](u32 element, u32 channel) {
        if (element == 0) {
            constexpr std::array<u32, 4> patterns{0x80000000u, 0x7FC01234u, 0xFFFFFFFFu, 0x00000001u};
            return patterns[channel];
        }
        return std::bit_cast<u32>(static_cast<float>(element * 4u + channel + 1u));
    };
    for (u32 i = 0; i < kElements; ++i) {
        h->w32(mapped + i * 4u, i * 10u);
        // R = i, G = 255 - i, B = 0x80, A = 0xFF (R in the low byte).
        h->w32(mapped + kColorByte + i * 4u,
               i | ((255u - i) << 8) | (0x80u << 16) | (0xFFu << 24));
        for (u32 channel = 0; channel < 4u; ++channel) {
            h->w32(mapped + kWideByte + i * kWideStride + channel * 4u,
                   wide_value(i, channel));
        }
    }
    for (u32 i = 0; i < kPackedBytes; i += 4u) h->w32(mapped + kPackedByte + i, 0xDEDEDEDEu);
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

    const GuestAddr descriptors =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);
    const u64 srv_cpu = h->cpu_start(descriptors);

    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    h->zero(kDesc, sl.size);
    h->w32(kDesc + sl.Format, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
    h->w32(kDesc + sl.Shader4ComponentMapping, kMapping);
    h->w64(kDesc + sl.Buffer_FirstElement, kColorByte / 4u);
    h->w32(kDesc + sl.Buffer_NumElements, kElements);
    (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                 {{data}, {kDesc}, {srv_cpu}});

    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_UINT);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w64(kDesc + ul.Buffer_FirstElement, 0);
    h->w32(kDesc + ul.Buffer_NumElements, kElements);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {srv_cpu + increment}});
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w64(kDesc + ul.Buffer_FirstElement, 0);
    h->w32(kDesc + ul.Buffer_NumElements, kOutBytes / 4u);
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{output}, {0}, {kDesc}, {srv_cpu + 2u * increment}});
    u32 packed_byte = kPackedByte;
    for (usize i = 0; i < kStrides.size(); ++i) {
        h->zero(kDesc, ul.size);
        h->w32(kDesc + ul.Format, kFormats[i]);
        h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
        h->w64(kDesc + ul.Buffer_FirstElement, packed_byte / kStrides[i]);
        h->w32(kDesc + ul.Buffer_NumElements, kPackedElements);
        (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                     {{data}, {0}, {kDesc}, {srv_cpu + (i + 3u) * increment}});
        packed_byte += kElements * kStrides[i];
    }

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{data}, Harness::wide(0), {upload}, Harness::wide(0),
                  Harness::wide(kUploadBytes)});
    h->transition(list, data, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    h->transition(list, output, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    h->write_ptr(kArray, descriptors);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{0}, Harness::wide(h->gpu_start(descriptors))});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{1}, Harness::wide(h->gpu_start(descriptors) + increment)});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    h->transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {output}, Harness::wide(0),
                  Harness::wide(kOutBytes)});
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(kOutBytes), {data}, Harness::wide(0),
                  Harness::wide(kElements * 4u)});
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(kOutBytes + kElements * 4u), {data},
                  Harness::wide(kPackedByte), Harness::wide(kPackedBytes)});
    h->run(dev, queue, list);

    const std::vector<u8> out = h->read_back(readback, kOutBytes + kElements * 4u + kPackedBytes);
    const auto word = [&](u32 byte) {
        u32 v = 0;
        std::memcpy(&v, out.data() + byte, 4);
        return v;
    };
    const auto bits = [](float f) {
        u32 v = 0;
        std::memcpy(&v, &f, 4);
        return v;
    };
    for (u32 i = 0; i < kElements; ++i) {
        EXPECT_EQ(word(i * 32u), i * 10u) << "original " << i;
        EXPECT_EQ(word(kOutBytes + i * 4u), i * 10u + 5u) << "counter " << i;
        EXPECT_EQ(word(i * 32u + 16u), bits(1.0f)) << "A " << i;
        EXPECT_EQ(word(i * 32u + 20u), bits(1.0f)) << "forced 1 " << i;
        EXPECT_EQ(word(i * 32u + 24u),
                  bits(static_cast<float>(i) / 255.0f)) << "R " << i;
        EXPECT_EQ(word(i * 32u + 28u), 0u) << "forced 0 " << i;
    }
    constexpr std::array<u8, 4> packed{42, 100, 153, 239};
    usize at = kOutBytes + kElements * 4u;
    for (const u32 stride : kStrides) {
        for (u32 element = 0; element < kElements; ++element) {
            for (u32 channel = 0; channel < stride; ++channel) {
                EXPECT_EQ(out[at++], element < kPackedElements ? packed[channel] : 0xDEu)
                    << "stride " << stride << ", element " << element << ", channel " << channel;
            }
        }
    }

    // Full-width reads preserve each channel's bits, component mapping,
    // bounds and type-specific defaults for missing components.
    constexpr std::array<u32, 4> kWideChannels{3u, 2u, 0u, 1u};
    constexpr u32 kWideMapping = 3u | (2u << 3) | (0u << 6) | (1u << 9) | (1u << 12);
    constexpr std::array<std::pair<u32, std::array<u32, 4>>, 3> kWideFormats{{
        {0x5555u, {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
                   DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT}},
        {0x4444u, {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_UINT,
                   DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32A32_UINT}},
        {0x3333u, {DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32G32_SINT,
                   DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32A32_SINT}},
    }};
    for (const auto& [return_types, formats] : kWideFormats) {
        const auto wide_shader = typed_raw_atomic_mapping_shader(return_types);
        ASSERT_TRUE(h->memory.write_bytes(kShader, wide_shader.data(), wide_shader.size()).is_ok());
        h->zero(kDesc, cl.size);
        h->write_ptr(kDesc + cl.pRootSignature, root);
        h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
        h->write_ptr(kDesc + cl.CS_BytecodeLength, wide_shader.size());
        const GuestAddr wide_pso =
            h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                           {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
        for (u32 channels = 1; channels <= formats.size(); ++channels) {
            const u32 format = formats[channels - 1u];
            SCOPED_TRACE(format);
            h->zero(kDesc, sl.size);
            h->w32(kDesc + sl.Format, format);
            h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
            h->w32(kDesc + sl.Shader4ComponentMapping, kWideMapping);
            h->w64(kDesc + sl.Buffer_FirstElement, kWideByte / (channels * 4u));
            h->w32(kDesc + sl.Buffer_NumElements, kWideElements);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{data}, {kDesc}, {srv_cpu}});
            const GuestAddr wide_list = h->list(dev, wide_pso);
            h->transition(wide_list, data, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            h->transition(wide_list, output, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            (void)h->com(wide_list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
            h->write_ptr(kArray, descriptors);
            (void)h->com(wide_list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
            (void)h->com(wide_list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                         {{0}, Harness::wide(h->gpu_start(descriptors))});
            (void)h->com(wide_list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                         {{1}, Harness::wide(h->gpu_start(descriptors) + increment)});
            (void)h->com(wide_list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
            h->transition(wide_list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COPY_SOURCE);
            h->transition(wide_list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COPY_SOURCE);
            (void)h->com(wide_list, GraphicsCommandListSlot::CopyBufferRegion,
                         {{readback}, Harness::wide(0), {output}, Harness::wide(0), Harness::wide(kOutBytes)});
            h->run(dev, queue, wide_list);
            const auto wide_out = h->read_back(readback, kOutBytes);
            for (u32 i = 0; i < kElements; ++i) {
                for (u32 channel = 0; channel < 4u; ++channel) {
                    u32 actual = 0;
                    std::memcpy(&actual, wide_out.data() + i * 32u + 16u + channel * 4u, 4);
                    const u32 source = kWideChannels[channel];
                    const u32 input_word = i * channels + source;
                    const u32 one = return_types == 0x5555u ? bits(1.0f) : 1u;
                    const u32 expected = source < channels && i < kWideElements
                        ? wide_value(input_word / 4u, input_word % 4u)
                        : (source == 3u && source >= channels ? one : 0u);
                    EXPECT_EQ(actual, expected);
                }
            }
        }
    }
}

// Learn: D3D12_GPU_VIRTUAL_ADDRESS is a UINT64. A root CBV is that address
// (D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT is 256). ps_rootconst writes
// cb0[0] to SV_Target, so the covered pixel is the float4 at the view.
//
// The triangle is the clip-space triangle that covers NDC [-1, 1] x [-1, 1]
// (the same 4x4 R8G8B8A8_UNORM target and 256-byte footprint the clear
// test reads). A 4x4 viewport's pixel centers sit at NDC
// x = (i + 0.5) / 2 - 1 and y = 1 - (j + 0.5) / 2, all strictly inside that
// triangle. A 1x1 target whose edge misses the pixel center is not a proof.
//
// The float4 at byte 0 of the same buffer is a different value. Binding the
// resource base, or dropping the byte offset, stores that sentinel (or the
// clear) instead of the view.
TEST_P(D3D12MetalTest, RootCbvAtFourGiBPlus256) {
    constexpr u64 kFourGiB = 0x100000000ull;
    constexpr u64 kTile = 65536ull;
    constexpr u64 kInto = 256ull;
    // {1, 0.5, 0.25, 1}. The clear test's UNORM rule (0.5 -> 128, 0.25 -> 64)
    // stores that as 0xFF4080FF. The float4 at byte 0 is {0, 1, 0, 1}
    // (0xFF00FF00). The clear is {0, 0, 0, 1} (0xFF000000).
    constexpr u32 kColor[4] = {0x3f800000u, 0x3f000000u, 0x3e800000u,
                               0x3f800000u};
    constexpr u32 kSentinel[4] = {0u, 0x3f800000u, 0u, 0x3f800000u};
    constexpr u32 kPixel = 0xFF4080FFu;
    constexpr u32 kRt = 4u;
    constexpr u32 kRow = 256u;
    static_assert(kInto == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    static_assert((kFourGiB + kInto) %
                      D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT ==
                  0u);

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    RootParameter cbv;
    cbv.parameter_type = D3D12_ROOT_PARAMETER_TYPE_CBV;
    cbv.shader_visibility = D3D12_SHADER_VISIBILITY_PIXEL;
    cbv.shader_register = 0;
    rs.parameters = {cbv};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    constexpr GuestAddr kVs = kShader;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kPosName = kData + 0x17000;
    constexpr GuestAddr kColName = kData + 0x17020;
    constexpr GuestAddr kElements = kData + 0x17100;
    constexpr GuestAddr kView = kData + 0x17200;
    constexpr GuestAddr kScissor = kData + 0x17240;
    constexpr GuestAddr kVbView = kData + 0x17280;
    constexpr GuestAddr kRtvSlot = kData + 0x17300;
    constexpr GuestAddr kClear = kData + 0x17320;
    ASSERT_TRUE(h->memory.write_bytes(kVs, g_sh_vs_color, sizeof(g_sh_vs_color))
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPs, g_sh_ps_rootconst, sizeof(g_sh_ps_rootconst))
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPosName,
                                 reinterpret_cast<const u8*>("POSITION"), 9)
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kColName, reinterpret_cast<const u8*>("COLOR"), 6)
                    .is_ok());
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    h->zero(kElements, static_cast<usize>(il.size) * 2u);
    h->write_ptr(kElements + il.SemanticName, kPosName);
    h->w32(kElements + il.Format, DXGI_FORMAT_R32G32_FLOAT);
    h->w32(kElements + il.AlignedByteOffset, 0);
    h->write_ptr(kElements + il.size + il.SemanticName, kColName);
    h->w32(kElements + il.size + il.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
    h->w32(kElements + il.size + il.AlignedByteOffset, 8);

    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kVs);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(g_sh_vs_color));
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(g_sh_ps_rootconst));
    const GuestAddr rt0 = kDesc + gl.BlendState_RenderTarget;
    h->w32(rt0 + blend.SrcBlend, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlend, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
    h->w32(kDesc + gl.InputLayout_NumElements, 2);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt,
        DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr color_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        kRow * kRt);
    const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const u64 rtv = h->cpu_start(rtvs);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    h->write_ptr(kRtvSlot, rtv);

    const float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
    ASSERT_TRUE(h->memory
                    .write_bytes(kClear, reinterpret_cast<const u8*>(clear_rgba),
                                 sizeof(clear_rgba))
                    .is_ok());
    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    const auto put_f = [&](GuestAddr at, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        h->w32(at, bits);
    };
    put_f(kView + vp.TopLeftX, 0.f);
    put_f(kView + vp.TopLeftY, 0.f);
    put_f(kView + vp.Width, static_cast<float>(kRt));
    put_f(kView + vp.Height, static_cast<float>(kRt));
    put_f(kView + vp.MinDepth, 0.f);
    put_f(kView + vp.MaxDepth, 1.f);
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.left, 0);
    h->w32(kScissor + rect.top, 0);
    h->w32(kScissor + rect.right, kRt);
    h->w32(kScissor + rect.bottom, kRt);

    const GuestAddr vertices = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(vertices, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr vmap = h->read_ptr(kOut2);
    const float tri[3][6] = {
        {-1.f, -1.f, 1.f, 0.f, 1.f, 1.f},
        {-1.f, 3.f, 1.f, 0.f, 1.f, 1.f},
        {3.f, -1.f, 1.f, 0.f, 1.f, 1.f},
    };
    ASSERT_TRUE(h->memory
                    .write_bytes(vmap, reinterpret_cast<const u8*>(tri), sizeof(tri))
                    .is_ok());
    (void)h->com(vertices, ResourceSlot::Unmap, {{0}, {0}});
    const u64 vertex_va = h->gpu_va(vertices);
    ASSERT_NE(vertex_va, 0u);
    ASSERT_GT(vertex_va, 0xFFFFFFFFull);
    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];
    h->w64(kVbView + vb.BufferLocation, vertex_va);
    h->w32(kVbView + vb.SizeInBytes, sizeof(tri));
    h->w32(kVbView + vb.StrideInBytes, 24);

    const GuestAddr constants = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 512);
    ASSERT_EQ(h->com(constants, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr cmap = h->read_ptr(kOut2);
    for (u32 c = 0; c < 4; ++c) {
        h->w32(cmap + c * 4u, kSentinel[c]);
        h->w32(cmap + kInto + c * 4u, kColor[c]);
    }
    (void)h->com(constants, ResourceSlot::Unmap, {{0}, {0}});
    const u64 constants_va = h->gpu_va(constants);
    ASSERT_NE(constants_va, 0u);
    ASSERT_GT(constants_va, 0xFFFFFFFFull);

    u32 color_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    const auto draw = [&](GuestAddr cb, u64 byte_offset, const char* where) {
        const u64 base = h->gpu_va(cb);
        ASSERT_NE(base, 0u) << where;
        ASSERT_GT(base, 0xFFFFFFFFull) << where;
        const u64 view = base + byte_offset;
        ASSERT_NE(byte_offset, 0u) << where;
        ASSERT_EQ(view % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, 0u)
            << where;
        const GuestAddr list = h->list(dev, pso);
        if (color_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            h->transition(list, color, color_state,
                          D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports,
                     {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects,
                     {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers,
                     {{0}, {1}, {kVbView}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature,
                     {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                     {{0}, Harness::wide(view)});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtvSlot}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::DrawInstanced,
                     {{3}, {1}, {0}, {0}});
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM,
                             kRt, kRt);
        h->run(dev, queue, list);
        color_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const std::vector<u8> pixels = h->read_back(color_out, kRow * kRt);
        for (u32 y = 0; y < kRt; ++y) {
            for (u32 x = 0; x < kRt; ++x) {
                u32 got = 0;
                std::memcpy(&got, pixels.data() + y * kRow + x * 4u, 4);
                EXPECT_EQ(got, kPixel)
                    << where << " pixel " << x << "," << y
                    << " (clear is 0xFF000000; byte 0 of the buffer is green)";
            }
        }
    };

    draw(constants, kInto, "upload+256");

    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.supports_tiled_resources()) {
        GTEST_SKIP() << "no placement sparse buffers";
    }
    constexpr u64 kWidth = kFourGiB + kTile;
    if (device.max_buffer_length() < kWidth) {
        GTEST_SKIP() << "Metal cannot address a buffer past 4 GiB";
    }
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
    h->w64(kDesc2 + rd.Width, kWidth);
    h->w32(kDesc2 + rd.Height, 1);
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    const GuestAddr reserved =
        h->made(h->com(dev, DeviceSlot::CreateReservedResource,
                       {{kDesc2},
                        {D3D12_RESOURCE_STATE_COPY_DEST},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));
    const u64 reserved_va = h->gpu_va(reserved);
    ASSERT_NE(reserved_va, 0u) << "x86 GetGPUVirtualAddress of a reserved buffer";
    ASSERT_GT(reserved_va, 0xFFFFFFFFull);
    ASSERT_EQ(reserved_va % kTile, 0u);

    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, kTile);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
    const GuestAddr heap_mem =
        h->made(h->com(dev, DeviceSlot::CreateHeap,
                       {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
    constexpr GuestAddr kCoord = kData + 0x17400;
    constexpr GuestAddr kRegion = kData + 0x17440;
    constexpr GuestAddr kFlag = kData + 0x17480;
    constexpr GuestAddr kHeapOff = kData + 0x174C0;
    h->w32(kCoord + 0, static_cast<u32>(kFourGiB / kTile));
    h->w32(kCoord + 4, 0);
    h->w32(kCoord + 8, 0);
    h->w32(kCoord + 12, 0);
    h->w32(kRegion + 0, 1);
    h->w32(kRegion + 4, 0);
    h->w32(kRegion + 8, 0);
    h->w32(kRegion + 12, 0);
    h->w32(kFlag, D3D12_TILE_RANGE_FLAG_NONE);
    h->w32(kHeapOff, 0);
    EXPECT_EQ(h->com(queue, CommandQueueSlot::UpdateTileMappings,
                     {{reserved},
                      {1},
                      {kCoord},
                      {kRegion},
                      {heap_mem},
                      {1},
                      {kFlag},
                      {kHeapOff},
                      {0},
                      {D3D12_TILE_MAPPING_FLAG_NONE}}),
              0u);

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{reserved}, Harness::wide(kFourGiB), {constants},
                  Harness::wide(0), Harness::wide(512)});
    h->transition(list, reserved, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (color_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        h->transition(list, color, color_state,
                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        color_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
    h->write_ptr(kArray, list);
    (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
    const GuestAddr fence =
        h->made(h->com(dev, DeviceSlot::CreateFence,
                       {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
    ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, Harness::wide(1)}),
              S_OK);
    ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion,
                     {Harness::wide(1), {0}}),
              S_OK);

    draw(reserved, kFourGiB + kInto, "4GiB+256");
}

namespace {

GraphicsState uint_targets(bool independent, u32 count) {
    GraphicsState state{};
    state.independent_blend = independent;
    state.num_render_targets = count;
    for (u32 index = 0; index < count; ++index) {
        state.rtv_formats[index] = DXGI_FORMAT_R8G8B8A8_UINT;
    }
    return state;
}

void enable_logic(RenderTargetBlend& blend, u32 op) {
    blend.logic_op_enable = true;
    blend.blend_enable = false;
    blend.logic_op = op;
}

}  // namespace

// D3D12_BLEND_DESC::IndependentBlendEnable false uses RenderTarget[0].
// True gives each UINT target its D3D12_RENDER_TARGET_BLEND_DESC::LogicOp.
// Both bitnesses: the decision is on the already-decoded blend state.
TEST_P(D3D12MetalTest, IndependentBlendGivesEachUintTargetItsLogicOp) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.supports_framebuffer_fetch()) {
        GTEST_SKIP() << "no framebuffer fetch: OutputMergerLogicOp is FALSE";
    }
    Frontend& frontend = h->manager->frontend();
    const char* api = "ID3D12Device::CreateGraphicsPipelineState";

    GraphicsState different = uint_targets(true, 2);
    enable_logic(different.blend[0], D3D12_LOGIC_OP_XOR);
    enable_logic(different.blend[1], D3D12_LOGIC_OP_AND);
    Frontend::LogicOpVariant varied{};
    EXPECT_EQ(frontend.logic_op_variant(different, varied, api), S_OK);
    EXPECT_TRUE(varied.per_target);
    EXPECT_EQ(varied.targets, 0x3u);
    EXPECT_EQ(varied.ops[0], D3D12_LOGIC_OP_XOR);
    EXPECT_EQ(varied.ops[1], D3D12_LOGIC_OP_AND);
    EXPECT_EQ(varied.component_masks[0], (std::array<u32, 4>{0xFFu, 0xFFu, 0xFFu, 0xFFu}));
    EXPECT_EQ(varied.component_masks[1], (std::array<u32, 4>{0xFFu, 0xFFu, 0xFFu, 0xFFu}));

    GraphicsState r32_and_rgba8 = uint_targets(true, 2);
    r32_and_rgba8.rtv_formats[0] = DXGI_FORMAT_R32_UINT;
    enable_logic(r32_and_rgba8.blend[0], D3D12_LOGIC_OP_XOR);
    enable_logic(r32_and_rgba8.blend[1], D3D12_LOGIC_OP_AND);
    Frontend::LogicOpVariant widths{};
    EXPECT_EQ(frontend.logic_op_variant(r32_and_rgba8, widths, api), S_OK);
    EXPECT_TRUE(widths.per_target);
    EXPECT_EQ(widths.component_masks[0], (std::array<u32, 4>{~0u, 0u, 0u, 0u}));
    EXPECT_EQ(widths.component_masks[1], (std::array<u32, 4>{0xFFu, 0xFFu, 0xFFu, 0xFFu}));

    GraphicsState shared = uint_targets(false, 2);
    enable_logic(shared.blend[0], D3D12_LOGIC_OP_XOR);
    enable_logic(shared.blend[1], D3D12_LOGIC_OP_AND);  // ignored
    Frontend::LogicOpVariant one{};
    EXPECT_EQ(frontend.logic_op_variant(shared, one, api), S_OK);
    EXPECT_FALSE(one.per_target);
    EXPECT_EQ(one.op, D3D12_LOGIC_OP_XOR);
    EXPECT_EQ(one.targets, 0x3u);
    EXPECT_EQ(one.ops[0], D3D12_LOGIC_OP_XOR);
    EXPECT_EQ(one.ops[1], D3D12_LOGIC_OP_XOR);

    GraphicsState same = uint_targets(true, 2);
    enable_logic(same.blend[0], D3D12_LOGIC_OP_XOR);
    enable_logic(same.blend[1], D3D12_LOGIC_OP_XOR);
    Frontend::LogicOpVariant equal{};
    EXPECT_EQ(frontend.logic_op_variant(same, equal, api), S_OK);
    EXPECT_FALSE(equal.per_target);
    EXPECT_EQ(equal.op, D3D12_LOGIC_OP_XOR);

    // The shader the pipeline compiles names each target's op. A shared
    // XOR and a per-target XOR/AND are different programs.
    const auto compile = [&](const Frontend::LogicOpVariant& logic) {
        std::vector<u8> bytes(fl111::g_ps_logic2,
                              fl111::g_ps_logic2 + sizeof(fl111::g_ps_logic2));
        CompiledShader shader{};
        EXPECT_EQ(frontend.compile_shader(
                      std::move(bytes), ::vitreo::graphics::ShaderStage::Fragment, shader,
                      api, nullptr, D3D12_SHADER_VISIBILITY_PIXEL, &logic),
                  S_OK);
        return shader.msl;
    };
    const std::string shared_msl = compile(one);
    const std::string split_msl = compile(varied);
    EXPECT_FALSE(shared_msl.empty());
    EXPECT_FALSE(split_msl.empty());
    EXPECT_NE(shared_msl, split_msl);
}

TEST_P(D3D12MetalTest, LogicOpFailuresStayInvalid) {
    Frontend& frontend = h->manager->frontend();
    const char* api = "ID3D12Device::CreateGraphicsPipelineState";

    GraphicsState both = uint_targets(true, 1);
    enable_logic(both.blend[0], D3D12_LOGIC_OP_XOR);
    both.blend[0].blend_enable = true;
    Frontend::LogicOpVariant out{};
    EXPECT_EQ(frontend.logic_op_variant(both, out, api), E_INVALIDARG);

    GraphicsState unorm = uint_targets(true, 1);
    unorm.rtv_formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    enable_logic(unorm.blend[0], D3D12_LOGIC_OP_XOR);
    EXPECT_EQ(frontend.logic_op_variant(unorm, out, api), E_INVALIDARG);

    GraphicsState range = uint_targets(true, 1);
    enable_logic(range.blend[0], D3D12_LOGIC_OP_OR_INVERTED + 1u);
    EXPECT_EQ(frontend.logic_op_variant(range, out, api), E_INVALIDARG);

    auto forced = std::make_unique<CapsContext>();
    forced->logic_ops = false;
    frontend.m_caps = std::move(forced);
    GraphicsState fetched = uint_targets(true, 1);
    enable_logic(fetched.blend[0], D3D12_LOGIC_OP_XOR);
    EXPECT_EQ(frontend.logic_op_variant(fetched, out, api), E_INVALIDARG);
}

// Learn (CopyTextureRegion, D3D12_BOX): texel coordinates, left/top/front
// inclusive and right/bottom/back exclusive. A Texture3D subresource is the
// mip (Learn, Subresources: ArraySize is 1). The words below are the bytes
// this test uploads. A box whose front is not 0 must leave z = 0 alone.
// One committed volume and one placed volume.
TEST_P(D3D12MetalTest, Texture3DBoxCopyLeavesTexelsOutsideTheBox) {
    constexpr u32 kExtent = 4;
    constexpr u32 kPitch = 256;
    constexpr u32 kSlice = kPitch * kExtent;
    constexpr u32 kSentinel = 0xA5A5A5A5u;
    const auto pattern = [](u32 x, u32 y, u32 z) {
        return 0xFF000000u | (z << 16) | (y << 8) | (x + 1u);
    };
    const auto inside = [](u32 y, u32 z) {
        return y >= 1u && y < 3u && z >= 1u && z < 3u;
    };

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const auto make_volume = [&](u32 flags) {
        const auto& hp = layout::D3D12_HEAP_PROPERTIES[GetParam()];
        const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
        h->zero(kDesc, hp.size);
        h->zero(kDesc2, rd.size);
        h->w32(kDesc + hp.Type, D3D12_HEAP_TYPE_DEFAULT);
        h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
        h->w64(kDesc2 + rd.Width, kExtent);
        h->w32(kDesc2 + rd.Height, kExtent);
        EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, kExtent)
                        .is_ok());
        EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
        h->w32(kDesc2 + rd.Format, DXGI_FORMAT_R8G8B8A8_UNORM);
        h->w32(kDesc2 + rd.SampleDesc_Count, 1);
        h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        h->w32(kDesc2 + rd.Flags, flags);
        return h->made(h->com(dev, DeviceSlot::CreateCommittedResource,
                              {{kDesc},
                               {0},
                               {kDesc2},
                               {D3D12_RESOURCE_STATE_COPY_DEST},
                               {0},
                               {h->iid(IID_ID3D12RESOURCE)},
                               {kOut}}));
    };
    const GuestAddr committed = make_volume(0);
    const GuestAddr source = make_volume(0);
    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, 1u << 20);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
    const GuestAddr heap =
        h->made(h->com(dev, DeviceSlot::CreateHeap,
                       {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    h->w64(kDesc2 + rd.Width, kExtent);
    h->w32(kDesc2 + rd.Height, kExtent);
    EXPECT_TRUE(
        h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, kExtent).is_ok());
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.Format, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    const GuestAddr placed = h->made(h->com(
        dev, DeviceSlot::CreatePlacedResource,
        {{heap},
         Harness::wide(0),
         {kDesc2},
         {D3D12_RESOURCE_STATE_COPY_DEST},
         {0},
         {h->iid(IID_ID3D12RESOURCE)},
         {kOut}}));

    const GuestAddr sentinel_buf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 65536);
    const GuestAddr pattern_buf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 65536);
    const GuestAddr committed_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 65536);
    const GuestAddr placed_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 65536);
    const auto fill = [&](GuestAddr buffer, bool use_pattern) {
        ASSERT_EQ(h->com(buffer, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        const GuestAddr host = h->read_ptr(kOut2);
        for (u32 z = 0; z < kExtent; ++z) {
            for (u32 y = 0; y < kExtent; ++y) {
                for (u32 x = 0; x < kExtent; ++x) {
                    const u32 word =
                        use_pattern ? pattern(x, y, z) : kSentinel;
                    h->w32(host + z * kSlice + y * kPitch + x * 4u, word);
                }
            }
        }
    };
    fill(sentinel_buf, false);
    fill(pattern_buf, true);

    const auto footprint_to = [&](GuestAddr list, GuestAddr buffer,
                                  GuestAddr texture, u32 dst_x, u32 dst_y,
                                  u32 dst_z, const u32* box) {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[GetParam()];
        h->zero(kDesc, l.size);
        h->zero(kDesc2, l.size);
        h->write_ptr(kDesc + l.pResource, texture);
        h->w32(kDesc + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        h->w32(kDesc + l.SubresourceIndex, 0);
        h->write_ptr(kDesc2 + l.pResource, buffer);
        h->w32(kDesc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
        h->w64(kDesc2 + l.PlacedFootprint_Offset, 0);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Format,
               DXGI_FORMAT_R8G8B8A8_UNORM);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Width, kExtent);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Height, kExtent);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Depth, kExtent);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_RowPitch, kPitch);
        GuestAddr box_at = 0;
        if (box != nullptr) {
            box_at = kData + 0x1800;
            for (u32 i = 0; i < 6; ++i) h->w32(box_at + i * 4u, box[i]);
        }
        (void)h->com(list, GraphicsCommandListSlot::CopyTextureRegion,
                     {{kDesc}, {dst_x}, {dst_y}, {dst_z}, {kDesc2}, {box_at}});
    };
    const auto volume_to_buffer = [&](GuestAddr list, GuestAddr buffer,
                                      GuestAddr texture) {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[GetParam()];
        h->zero(kDesc, l.size);
        h->zero(kDesc2, l.size);
        h->write_ptr(kDesc + l.pResource, buffer);
        h->w32(kDesc + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
        h->w64(kDesc + l.PlacedFootprint_Offset, 0);
        h->w32(kDesc + l.PlacedFootprint_Footprint_Format,
               DXGI_FORMAT_R8G8B8A8_UNORM);
        h->w32(kDesc + l.PlacedFootprint_Footprint_Width, kExtent);
        h->w32(kDesc + l.PlacedFootprint_Footprint_Height, kExtent);
        h->w32(kDesc + l.PlacedFootprint_Footprint_Depth, kExtent);
        h->w32(kDesc + l.PlacedFootprint_Footprint_RowPitch, kPitch);
        h->write_ptr(kDesc2 + l.pResource, texture);
        h->w32(kDesc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        h->w32(kDesc2 + l.SubresourceIndex, 0);
        (void)h->com(list, GraphicsCommandListSlot::CopyTextureRegion,
                     {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
    };
    const u32 box[6] = {0, 1, 1, kExtent, 3, 3};
    const GuestAddr list = h->list(dev);
    footprint_to(list, sentinel_buf, committed, 0, 0, 0, nullptr);
    footprint_to(list, pattern_buf, committed, 0, 1, 1, box);
    footprint_to(list, pattern_buf, source, 0, 0, 0, nullptr);
    footprint_to(list, sentinel_buf, placed, 0, 0, 0, nullptr);
    {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[GetParam()];
        h->zero(kDesc, l.size);
        h->zero(kDesc2, l.size);
        h->write_ptr(kDesc + l.pResource, placed);
        h->w32(kDesc + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        h->write_ptr(kDesc2 + l.pResource, source);
        h->w32(kDesc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        const GuestAddr box_at = kData + 0x1900;
        for (u32 i = 0; i < 6; ++i) h->w32(box_at + i * 4u, box[i]);
        (void)h->com(list, GraphicsCommandListSlot::CopyTextureRegion,
                     {{kDesc}, {0}, {1}, {1}, {kDesc2}, {box_at}});
    }
    volume_to_buffer(list, committed_out, committed);
    volume_to_buffer(list, placed_out, placed);
    h->run(dev, queue, list);

    const auto check = [&](const std::vector<u8>& bytes, const char* name) {
        ASSERT_GE(bytes.size(), static_cast<usize>(kSlice) * kExtent) << name;
        for (u32 z = 0; z < kExtent; ++z) {
            for (u32 y = 0; y < kExtent; ++y) {
                for (u32 x = 0; x < kExtent; ++x) {
                    u32 word = 0;
                    std::memcpy(&word,
                                bytes.data() + z * kSlice + y * kPitch + x * 4u,
                                4);
                    const u32 want =
                        inside(y, z) ? pattern(x, y, z) : kSentinel;
                    EXPECT_EQ(word, want)
                        << name << " z=" << z << " y=" << y << " x=" << x;
                }
            }
        }
    };
    check(h->read_back(committed_out, static_cast<usize>(kSlice) * kExtent),
          "committed footprint box");
    check(h->read_back(placed_out, static_cast<usize>(kSlice) * kExtent),
          "placed texture box");
}

// Learn (BeginRenderPass, D3D12_RENDER_PASS_TIER_0): tier 0 records an
// ordinary copy. SUSPENDING_PASS / RESUMING_PASS in one ExecuteCommandLists
// keep the bound mip and W range of a Texture3D render target. The restored
// words are the bytes uploaded before the suspend; the other W slices keep
// the bytes uploaded across the suspend.
TEST_P(D3D12MetalTest, Texture3DSuspendRestoresTheBoundWRange) {
    constexpr u32 kExtent = 4;
    constexpr u32 kPitch = 256;
    constexpr u32 kSlice = kPitch * kExtent;
    constexpr u32 kSentinel = 0xA5A5A5A5u;
    const auto pattern = [](u32 x, u32 y, u32 z) {
        return 0xFF000000u | (z << 16) | (y << 8) | (x + 1u);
    };

    const GuestAddr dev = h->device();
    for (u32 i = 0; i < 12; i += 4) h->w32(kDesc + i, 0xFFFFFFFFu);
    ASSERT_EQ(h->com(dev, DeviceSlot::CheckFeatureSupport,
                     {{D3D12_FEATURE_D3D12_OPTIONS5}, {kDesc}, {12}}),
              S_OK);
    EXPECT_EQ(h->r32(kDesc + 4), 0u);

    const GuestAddr queue = h->queue(dev);
    const auto& hp = layout::D3D12_HEAP_PROPERTIES[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc, hp.size);
    h->zero(kDesc2, rd.size);
    h->w32(kDesc + hp.Type, D3D12_HEAP_TYPE_DEFAULT);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    h->w64(kDesc2 + rd.Width, kExtent);
    h->w32(kDesc2 + rd.Height, kExtent);
    EXPECT_TRUE(
        h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, kExtent).is_ok());
    EXPECT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.Format, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    h->w32(kDesc2 + rd.Flags, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr volume = h->made(h->com(
        dev, DeviceSlot::CreateCommittedResource,
        {{kDesc},
         {0},
         {kDesc2},
         {D3D12_RESOURCE_STATE_COPY_DEST},
         {0},
         {h->iid(IID_ID3D12RESOURCE)},
         {kOut}}));
    const GuestAddr pattern_buf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 65536);
    const GuestAddr sentinel_buf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 65536);
    const GuestAddr readback = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 65536);
    const auto fill = [&](GuestAddr buffer, bool use_pattern) {
        ASSERT_EQ(h->com(buffer, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        const GuestAddr host = h->read_ptr(kOut2);
        for (u32 z = 0; z < kExtent; ++z) {
            for (u32 y = 0; y < kExtent; ++y) {
                for (u32 x = 0; x < kExtent; ++x) {
                    h->w32(host + z * kSlice + y * kPitch + x * 4u,
                           use_pattern ? pattern(x, y, z) : kSentinel);
                }
            }
        }
    };
    fill(pattern_buf, true);
    fill(sentinel_buf, false);

    const GuestAddr rtvs =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const u64 rtv = h->cpu_start(rtvs);
    const auto& rv = layout::D3D12_RENDER_TARGET_VIEW_DESC[GetParam()];
    h->zero(kDesc, rv.size);
    h->w32(kDesc + rv.Format, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc + rv.ViewDimension, D3D12_RTV_DIMENSION_TEXTURE3D);
    h->w32(kDesc + rv.Texture3D_MipSlice, 0);
    h->w32(kDesc + rv.Texture3D_FirstWSlice, 1);
    h->w32(kDesc + rv.Texture3D_WSize, 2);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView,
                 {{volume}, {kDesc}, {rtv}});

    const auto copy_full = [&](GuestAddr list, GuestAddr buffer, bool to_texture) {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[GetParam()];
        h->zero(kDesc, l.size);
        h->zero(kDesc2, l.size);
        GuestAddr footprint = to_texture ? kDesc2 : kDesc;
        GuestAddr image = to_texture ? kDesc : kDesc2;
        h->write_ptr(footprint + l.pResource, buffer);
        h->w32(footprint + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
        h->w64(footprint + l.PlacedFootprint_Offset, 0);
        h->w32(footprint + l.PlacedFootprint_Footprint_Format,
               DXGI_FORMAT_R8G8B8A8_UNORM);
        h->w32(footprint + l.PlacedFootprint_Footprint_Width, kExtent);
        h->w32(footprint + l.PlacedFootprint_Footprint_Height, kExtent);
        h->w32(footprint + l.PlacedFootprint_Footprint_Depth, kExtent);
        h->w32(footprint + l.PlacedFootprint_Footprint_RowPitch, kPitch);
        h->write_ptr(image + l.pResource, volume);
        h->w32(image + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        (void)h->com(list, GraphicsCommandListSlot::CopyTextureRegion,
                     {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
    };
    const auto& pass = layout::D3D12_RENDER_PASS_RENDER_TARGET_DESC[GetParam()];
    const GuestAddr kRt = kData + 0x7000;
    h->zero(kRt, pass.size);
    h->write_ptr(kRt + pass.cpuDescriptor_ptr, rtv);
    h->w32(kRt + pass.BeginningAccess_Type,
           D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE);
    h->w32(kRt + pass.EndingAccess_Type,
           D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE);

    const GuestAddr first = h->list(dev);
    copy_full(first, pattern_buf, true);
    h->transition(first, volume, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_RENDER_TARGET);
    (void)h->com(first, GraphicsCommandListSlot::BeginRenderPass,
                 {{1}, {kRt}, {0}, {D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS}});
    (void)h->com(first, GraphicsCommandListSlot::EndRenderPass, {});
    h->transition(first, volume, D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_COPY_DEST);
    copy_full(first, sentinel_buf, true);
    ASSERT_EQ(h->com(first, GraphicsCommandListSlot::Close, {}), S_OK);

    const GuestAddr second = h->list(dev);
    (void)h->com(second, GraphicsCommandListSlot::BeginRenderPass,
                 {{1}, {kRt}, {0}, {D3D12_RENDER_PASS_FLAG_RESUMING_PASS}});
    (void)h->com(second, GraphicsCommandListSlot::EndRenderPass, {});
    h->transition(second, volume, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy_full(second, readback, false);
    ASSERT_EQ(h->com(second, GraphicsCommandListSlot::Close, {}), S_OK);

    h->write_ptr(kArray, first);
    h->write_ptr(kArray + h->ptr_size(), second);
    (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{2}, {kArray}});
    const GuestAddr fence =
        h->made(h->com(dev, DeviceSlot::CreateFence,
                       {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
    ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, Harness::wide(1)}),
              S_OK);
    ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion,
                     {Harness::wide(1), {0}}),
              S_OK);

    const std::vector<u8> out =
        h->read_back(readback, static_cast<usize>(kSlice) * kExtent);
    for (u32 z = 0; z < kExtent; ++z) {
        for (u32 y = 0; y < kExtent; ++y) {
            for (u32 x = 0; x < kExtent; ++x) {
                u32 word = 0;
                std::memcpy(&word,
                            out.data() + z * kSlice + y * kPitch + x * 4u, 4);
                const bool kept = z == 1u || z == 2u;
                EXPECT_EQ(word, kept ? pattern(x, y, z) : kSentinel)
                    << "z=" << z << " y=" << y << " x=" << x;
            }
        }
    }
}

void push_u32(std::vector<u8>& out, u32 word) {
    for (unsigned byte = 0; byte < 4; ++byte) {
        out.push_back(static_cast<u8>((word >> (byte * 8)) & 0xFFu));
    }
}

struct SoSigEl {
    const char* name;
    u32 index;
    u32 system_value;
    u32 component_type;
    u32 reg;
    u32 mask;
};

std::vector<u8> so_signature_chunk(const std::vector<SoSigEl>& elements) {
    std::vector<u8> data;
    push_u32(data, static_cast<u32>(elements.size()));
    push_u32(data, 8u);
    std::vector<u8> strings;
    const u32 strings_at = 8u + 24u * static_cast<u32>(elements.size());
    for (const auto& element : elements) {
        push_u32(data, strings_at + static_cast<u32>(strings.size()));
        push_u32(data, element.index);
        push_u32(data, element.system_value);
        push_u32(data, element.component_type);
        push_u32(data, element.reg);
        push_u32(data, element.mask | (element.mask << 8));
        for (const char* c = element.name; *c != 0; ++c) strings.push_back(*c);
        strings.push_back(0);
    }
    while (strings.size() % 4 != 0) strings.push_back(0);
    data.insert(data.end(), strings.begin(), strings.end());
    return data;
}

/// A DXBC container of shader tokens and its two signatures.
std::vector<u8> so_dxbc(const std::vector<u32>& tokens,
                        const std::vector<SoSigEl>& inputs,
                        const std::vector<SoSigEl>& outputs) {
    std::vector<u8> code;
    for (const u32 token : tokens) push_u32(code, token);
    const std::array<std::pair<u32, std::vector<u8>>, 3> chunks{{
        {0x4E475349u, so_signature_chunk(inputs)},
        {0x4E47534Fu, so_signature_chunk(outputs)},
        {0x58454853u, code},
    }};
    u32 at = 32u + 4u * static_cast<u32>(chunks.size());
    std::vector<u32> offsets;
    for (const auto& chunk : chunks) {
        offsets.push_back(at);
        at += 8u + static_cast<u32>(chunk.second.size());
    }
    std::vector<u8> blob;
    push_u32(blob, 0x43425844u);
    for (int i = 0; i < 4; ++i) push_u32(blob, 0u);
    push_u32(blob, 1u);
    push_u32(blob, at);
    push_u32(blob, static_cast<u32>(chunks.size()));
    for (const u32 offset : offsets) push_u32(blob, offset);
    for (const auto& chunk : chunks) {
        push_u32(blob, chunk.first);
        push_u32(blob, static_cast<u32>(chunk.second.size()));
        blob.insert(blob.end(), chunk.second.begin(), chunk.second.end());
    }
    u8 hash[16]{};
    ::vitreo::graphics::dxbc_container_checksum(blob.data(), at, hash);
    std::memcpy(blob.data() + 4, hash, sizeof(hash));
    return blob;
}

TEST_P(D3D12MetalTest, ShaderReadTransitionsKeepTheRenderEncoderOpen) {
    namespace fp = ::vitreo::graphics::frame_profile;
    using namespace ::vitreo::graphics::dxbc_spirv_detail;
    constexpr u32 kExtent = 4;
    constexpr u32 kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr u32 kPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kView = kData + 0x17000;
    constexpr GuestAddr kLeft = kData + 0x17040;
    constexpr GuestAddr kRight = kData + 0x17080;
    constexpr GuestAddr kRed = kData + 0x170C0;
    constexpr GuestAddr kBlue = kData + 0x17100;
    constexpr GuestAddr kRtv = kData + 0x17140;
    constexpr u32 kPixel = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr u32 kBoth = kPixel | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr u32 kTarget = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr u32 kCopySource = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr u32 kCopyDest = D3D12_RESOURCE_STATE_COPY_DEST;
    const GuestAddr dev = h->device(), queue = h->queue(dev);

    RootSignatureDesc rs;
    RootDescriptorRange range;
    range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.num_descriptors = 1;
    RootParameter parameter;
    parameter.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.ranges.push_back(range);
    rs.parameters.push_back(parameter);
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    // Load t0[0,0,mip 0]. Both graphics passes read the same real SRV.
    const auto signature = ::vitreo::graphics::parse_dxbc(g_sh_ps_color, sizeof(g_sh_ps_color));
    ASSERT_TRUE(signature.valid());
    ASSERT_EQ(signature.output_signature.size(), 1u);
    const auto& output_signature = signature.output_signature.front();
    const auto ps = so_dxbc({
        0x00000050u, 20u, 0x04001858u, 0x00107000u, 0u, 0x00005555u,
        0x03000065u, 0x001020F2u, 0u,
        (10u << 24) | static_cast<u32>(Sm4Opcode::LD), 0x001020F2u, 0u,
        0x00004002u, 0u, 0u, 0u, 0u, 0x00107E46u, 0u,
        (1u << 24) | static_cast<u32>(Sm4Opcode::RET)},
        {}, {{output_signature.semantic_name.c_str(), output_signature.semantic_index,
              output_signature.system_value_type, output_signature.component_type,
              output_signature.register_num, output_signature.component_mask}});
    using d3d12_dual_source::fullscreen_vs;
    ASSERT_TRUE(h->memory.write_bytes(kShader, fullscreen_vs, sizeof(fullscreen_vs)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPs, ps.data(), ps.size()).is_ok());
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(fullscreen_vs));
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, ps.size());
    h->w32(kDesc + gl.BlendState_RenderTarget +
           layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()].RenderTargetWriteMask,
           D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, ~0u);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, kFormat);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);

    const auto& view = layout::D3D12_VIEWPORT[GetParam()];
    h->zero(kView, view.size);
    h->w32(kView + view.Width, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + view.Height, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + view.MaxDepth, std::bit_cast<u32>(1.f));
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->zero(kLeft, rect.size);
    h->zero(kRight, rect.size);
    h->w32(kLeft + rect.right, kExtent / 2);
    h->w32(kLeft + rect.bottom, kExtent);
    h->w32(kRight + rect.left, kExtent / 2);
    h->w32(kRight + rect.right, kExtent);
    h->w32(kRight + rect.bottom, kExtent);
    const std::array<float, 4> red{1, 0, 0, 1}, blue{0, 0, 1, 1};
    ASSERT_TRUE(h->memory.write_bytes(kRed, reinterpret_cast<const u8*>(red.data()), sizeof(red)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kBlue, reinterpret_cast<const u8*>(blue.data()), sizeof(blue)).is_ok());

    enum class Boundary { Read, Mixed, Split, Write };
    const auto& barrier = layout::D3D12_RESOURCE_BARRIER[GetParam()];
    const auto encode_transition = [&](GuestAddr at, GuestAddr resource, u32 before,
                                       u32 after, u32 flags) {
        h->zero(at, barrier.size);
        h->w32(at + barrier.Type, D3D12_RESOURCE_BARRIER_TYPE_TRANSITION);
        h->w32(at + barrier.Flags, flags);
        h->write_ptr(at + barrier.Transition_pResource, resource);
        h->w32(at + barrier.Transition_Subresource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
        h->w32(at + barrier.Transition_StateBefore, before);
        h->w32(at + barrier.Transition_StateAfter, after);
    };
    struct ProfileRestore {
        bool was_enabled{fp::enabled()};
        ~ProfileRestore() { fp::set_enabled_for_testing(was_enabled); }
    } profile_restore;
    fp::set_enabled_for_testing(true);
    std::array<u64, 4> counts{};
    for (const Boundary kind : {Boundary::Read, Boundary::Mixed, Boundary::Split,
                                Boundary::Write}) {
        SCOPED_TRACE(static_cast<u32>(kind));
        const auto make_rtv_resource = [&](u32 width, u32 height) {
            return h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, kTarget,
                D3D12_RESOURCE_DIMENSION_TEXTURE2D, width, height, kFormat,
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        };
        const GuestAddr source = make_rtv_resource(1, 1);
        const GuestAddr target = make_rtv_resource(kExtent, kExtent);
        const GuestAddr output = h->buffer(dev, D3D12_HEAP_TYPE_READBACK, kCopyDest,
                                          kPitch * kExtent);
        const GuestAddr staging = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, 256);
        const GuestAddr marker = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kCopyDest, 256);
        const GuestAddr marker_read = h->buffer(dev, D3D12_HEAP_TYPE_READBACK, kCopyDest, 256);
        ASSERT_EQ(h->com(staging, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        h->w32(h->read_ptr(kOut2), 0x5adc1234u);
        (void)h->com(staging, ResourceSlot::Unmap, {{0}, {0}});
        const u32 increment = static_cast<u32>(h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                                       {{D3D12_DESCRIPTOR_HEAP_TYPE_RTV}}));
        const u64 src_rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false));
        const u64 dst_rtv = src_rtv + increment;
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{source}, {0}, {src_rtv}});
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{target}, {0}, {dst_rtv}});
        h->write_ptr(kRtv, dst_rtv);
        const GuestAddr srv_heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{source}, {0}, {h->cpu_start(srv_heap)}});
        const GuestAddr list = h->list(dev, pso);
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{src_rtv}, {kRed}, {0}, {0}});
        h->transition(list, source, kTarget, kPixel);
        // The unrelated blit ends before the first render encoder, leaving a
        // fence in the current ordering group. A global barrier between the
        // two draws would close that encoder.
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{marker}, Harness::wide(0), {staging}, Harness::wide(0), Harness::wide(4)});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        h->write_ptr(kArray, srv_heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(srv_heap))});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets, {{1}, {kRtv}, {0}, {0}});
        const auto draw = [&](GuestAddr scissor) {
            (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {scissor}});
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{3}, {1}, {0}, {0}});
        };
        draw(kLeft);
        if (kind == Boundary::Write) {
            h->transition(list, source, kPixel, kTarget);
            (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                         {{src_rtv}, {kBlue}, {0}, {0}});
            h->transition(list, source, kTarget, kPixel);
        } else if (kind == Boundary::Split) {
            for (u32 flags : {D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY,
                              D3D12_RESOURCE_BARRIER_FLAG_END_ONLY}) {
                encode_transition(kDesc, source, kPixel, kBoth, flags);
                (void)h->com(list, GraphicsCommandListSlot::ResourceBarrier, {{1}, {kDesc}});
            }
        } else {
            encode_transition(kDesc, source, kPixel, kBoth, D3D12_RESOURCE_BARRIER_FLAG_NONE);
            if (kind == Boundary::Mixed) {
                encode_transition(kDesc + barrier.size, marker, kCopyDest, kCopySource,
                                  D3D12_RESOURCE_BARRIER_FLAG_NONE);
            }
            (void)h->com(list, GraphicsCommandListSlot::ResourceBarrier,
                         {{kind == Boundary::Mixed ? 2u : 1u}, {kDesc}});
        }
        draw(kRight);
        h->transition(list, target, kTarget, kCopySource);
        h->copy_to_footprint(list, output, target, kFormat, kExtent, kExtent);
        if (kind != Boundary::Mixed) h->transition(list, marker, kCopyDest, kCopySource);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{marker_read}, Harness::wide(0), {marker}, Harness::wide(0), Harness::wide(4)});
        (void)fp::take();
        h->run(dev, queue, list);
        counts[static_cast<usize>(kind)] =
            fp::take().counters[static_cast<usize>(fp::Counter::RenderEncoders)];
        const auto pixels = h->read_back(output, kPitch * kExtent);
        for (u32 y = 0; y < kExtent; ++y) {
            for (u32 x = 0; x < kExtent; ++x) {
                u32 pixel;
                std::memcpy(&pixel, pixels.data() + y * kPitch + x * 4, 4);
                EXPECT_EQ(pixel, kind == Boundary::Write && x >= kExtent / 2
                                     ? 0xffff0000u : 0xff0000ffu);
            }
        }
        const auto marker_bytes = h->read_back(marker_read, 4);
        u32 marker_value;
        std::memcpy(&marker_value, marker_bytes.data(), 4);
        EXPECT_EQ(marker_value, 0x5adc1234u);
        if (kind == Boundary::Read) {
            const GuestAddr invalid_list = h->list(dev);
            encode_transition(kDesc, source, kBoth, kPixel, D3D12_RESOURCE_BARRIER_FLAG_NONE);
            encode_transition(kDesc + barrier.size, source, kBoth, kPixel,
                              D3D12_RESOURCE_BARRIER_FLAG_NONE);
            // The first transition is eligible for elision. The second must
            // still be validated against the source's one subresource.
            h->w32(kDesc + barrier.size + barrier.Transition_Subresource, 1);
            (void)h->com(invalid_list, GraphicsCommandListSlot::ResourceBarrier,
                         {{2}, {kDesc}});
            EXPECT_EQ(h->com(invalid_list, GraphicsCommandListSlot::Close, {}), E_INVALIDARG);
        }
    }
    // The blit's fence is waited for inside the open encoder
    // (VITREO_METAL_PRECISE_ATTACHMENT_BARRIERS) instead of ending it.
    const u64 ordered = switches::graphics_metal::metal_precise_attachment_barriers.enabled()
                            ? 0u : 1u;
    EXPECT_EQ(counts[1], counts[0] + ordered) << "read-only vs mixed";
    EXPECT_EQ(counts[2], counts[0] + ordered) << "read-only vs split";
    EXPECT_GT(counts[3], counts[0]) << "read-only vs write";
}

/// Geometry-shader draws of one render pass are expanded ahead of it
/// (Replayer::hoist_expansions): each still reads its own root constants, and
/// however many follow one another, the pass is not ended for them.
TEST_P(D3D12MetalTest, GeometryShaderDrawsOfAPassAreExpandedTogether) {
    namespace fp = ::vitreo::graphics::frame_profile;
    constexpr u32 kExtent = 8;
    constexpr u32 kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr u32 kPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr GuestAddr kGs = kShader + 0x1000;
    constexpr GuestAddr kPs = kShader + 0x2000;
    constexpr GuestAddr kView = kData + 0x17000;
    constexpr GuestAddr kScissor = kData + 0x17040;
    constexpr GuestAddr kConstants = kData + 0x17080;
    constexpr GuestAddr kBlack = kData + 0x170C0;
    constexpr GuestAddr kRtv = kData + 0x17100;
    const GuestAddr dev = h->device(), queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter parameter;
    parameter.parameter_type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameter.num_32bit_values = 8;
    rs.parameters.push_back(parameter);
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    const std::vector<SoSigEl> varyings{{"SV_Position", 0, 1, 3, 0, 0xF},
                                        {"TEXCOORD", 0, 0, 3, 1, 0xF}};
    // vs_4_0: SV_Position = cb0[0], TEXCOORD0 = cb0[1].
    const auto vs = so_dxbc({
        0x00010040u, 26u,
        0x04000059u, 0x00208E46u, 0u, 2u,
        0x04000067u, 0x001020F2u, 0u, 1u,
        0x03000065u, 0x001020F2u, 1u,
        0x06000036u, 0x001020F2u, 0u, 0x00208E46u, 0u, 0u,
        0x06000036u, 0x001020F2u, 1u, 0x00208E46u, 0u, 1u,
        0x0100003Eu}, {}, varyings);
    // gs_4_0: one point in, the same point out.
    const auto gs = so_dxbc({
        0x00020040u, 36u,
        0x05000061u, 0x002010F2u, 1u, 0u, 1u,
        0x0400005Fu, 0x002010F2u, 1u, 1u,
        0x0100085Du,
        0x0100085Cu,
        0x04000067u, 0x001020F2u, 0u, 1u,
        0x03000065u, 0x001020F2u, 1u,
        0x0200005Eu, 1u,
        0x06000036u, 0x001020F2u, 0u, 0x00201E46u, 0u, 0u,
        0x06000036u, 0x001020F2u, 1u, 0x00201E46u, 0u, 1u,
        0x01000013u,
        0x0100003Eu}, varyings, varyings);
    // ps_4_0: SV_Target = TEXCOORD0.
    const auto ps = so_dxbc({
        0x00000040u, 14u,
        0x03001062u, 0x001010F2u, 1u,
        0x03000065u, 0x001020F2u, 0u,
        0x05000036u, 0x001020F2u, 0u, 0x00101E46u, 1u,
        0x0100003Eu}, varyings, {{"SV_Target", 0, 0, 3, 0, 0xF}});
    ASSERT_TRUE(h->memory.write_bytes(kShader, vs.data(), vs.size()).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kGs, gs.data(), gs.size()).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPs, ps.data(), ps.size()).is_ok());
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, vs.size());
    h->write_ptr(kDesc + gl.GS_pShaderBytecode, kGs);
    h->write_ptr(kDesc + gl.GS_BytecodeLength, gs.size());
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, ps.size());
    h->w32(kDesc + gl.BlendState_RenderTarget +
           layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()].RenderTargetWriteMask,
           D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, ~0u);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, kFormat);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);

    const auto& view = layout::D3D12_VIEWPORT[GetParam()];
    h->zero(kView, view.size);
    h->w32(kView + view.Width, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + view.Height, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + view.MaxDepth, std::bit_cast<u32>(1.f));
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->zero(kScissor, rect.size);
    h->w32(kScissor + rect.right, kExtent);
    h->w32(kScissor + rect.bottom, kExtent);
    const std::array<float, 4> black{};
    ASSERT_TRUE(h->memory.write_bytes(kBlack, reinterpret_cast<const u8*>(black.data()),
                                      sizeof(black)).is_ok());
    const GuestAddr target = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_DIMENSION_TEXTURE2D, kExtent,
        kExtent, kFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const u64 rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false));
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{target}, {0}, {rtv}});
    h->write_ptr(kRtv, rtv);

    struct ProfileRestore {
        bool was_enabled{fp::enabled()};
        ~ProfileRestore() { fp::set_enabled_for_testing(was_enabled); }
    } profile_restore;
    fp::set_enabled_for_testing(true);
    std::array<u64, 2> render{}, compute{};
    const std::array<u32, 2> draws{2, kExtent};
    for (usize round = 0; round < draws.size(); ++round) {
        SCOPED_TRACE(draws[round]);
        const GuestAddr output = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST, kPitch * kExtent);
        const GuestAddr list = h->list(dev, pso);
        if (round != 0) {
            h->transition(list, target, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kBlack}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_POINTLIST}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets, {{1}, {kRtv}, {0}, {0}});
        for (u32 i = 0; i < draws[round]; ++i) {
            // Draw i colors pixel (i, i) with its number.
            const float at = (2.f * static_cast<float>(i) + 1.f) / float{kExtent} - 1.f;
            const std::array<float, 8> constants{
                at, -at, 0.f, 1.f, static_cast<float>(i + 1) / 255.f, 0.f, 1.f, 1.f};
            ASSERT_TRUE(h->memory.write_bytes(kConstants,
                reinterpret_cast<const u8*>(constants.data()), sizeof(constants)).is_ok());
            (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRoot32BitConstants,
                         {{0}, {8}, {kConstants}, {0}});
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{1}, {1}, {0}, {0}});
        }
        h->transition(list, target, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, output, target, kFormat, kExtent, kExtent);
        (void)fp::take();
        h->run(dev, queue, list);
        const fp::Snapshot snap = fp::take();
        render[round] = snap.counters[static_cast<usize>(fp::Counter::RenderEncoders)];
        compute[round] = snap.counters[static_cast<usize>(fp::Counter::ComputeEncoders)];
        const auto pixels = h->read_back(output, kPitch * kExtent);
        for (u32 y = 0; y < kExtent; ++y) {
            for (u32 x = 0; x < kExtent; ++x) {
                u32 pixel = 0;
                std::memcpy(&pixel, pixels.data() + y * kPitch + x * 4, 4);
                EXPECT_EQ(pixel, x == y && x < draws[round] ? 0xffff0000u + x + 1u : 0u)
                    << x << "," << y;
            }
        }
    }
    EXPECT_EQ(render[1], render[0]);
    EXPECT_EQ(compute[1], compute[0]);
}

/// VITREO_METAL_PRECISE_ATTACHMENT_BARRIERS. Between two draws to one render
/// target (a placed texture), a barrier that names another texture -- even
/// one placed over the same bytes -- leaves the render encoder open; an
/// aliasing barrier on those bytes, or a transition of the bound target
/// itself, ends it. A texture written by a dispatch before the pass and read
/// after a UAV -> SRV transition inside it sees the dispatch's texel.
TEST_P(D3D12MetalTest, AttachmentTransitionsEndOnlyThePassOfTheirTexture) {
    namespace fp = ::vitreo::graphics::frame_profile;
    using namespace ::vitreo::graphics::dxbc_spirv_detail;
    const bool precise =
        switches::graphics_metal::metal_precise_attachment_barriers.enabled();
    constexpr u32 kExtent = 4;
    constexpr u32 kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr u32 kPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kCs = kShader + 0x2000;
    constexpr GuestAddr kView = kData + 0x17000;
    constexpr GuestAddr kLeft = kData + 0x17040;
    constexpr GuestAddr kRight = kData + 0x17080;
    constexpr GuestAddr kRed = kData + 0x170C0;
    constexpr GuestAddr kRtv = kData + 0x17140;
    constexpr u32 kPixel = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr u32 kTarget = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr u32 kCopySource = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr u32 kCopyDest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr u32 kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    constexpr u64 kPlacement = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    const GuestAddr dev = h->device(), queue = h->queue(dev);

    const auto make_root = [&](u32 range_type) {
        RootSignatureDesc rs;
        RootDescriptorRange range;
        range.range_type = range_type;
        range.num_descriptors = 1;
        RootParameter parameter;
        parameter.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.ranges.push_back(range);
        rs.parameters.push_back(parameter);
        std::vector<u8> blob;
        std::string error;
        EXPECT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
                  S_OK) << error;
        EXPECT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
        return h->made(h->com(dev, DeviceSlot::CreateRootSignature,
            {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    };
    const GuestAddr root = make_root(D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
    const GuestAddr compute_root = make_root(D3D12_DESCRIPTOR_RANGE_TYPE_UAV);
    ASSERT_NE(root, 0u);
    ASSERT_NE(compute_root, 0u);

    // ps: o0 = t0.Load(0). cs: u0[0, 0] = (0, 0, 1, 1).
    const auto signature = ::vitreo::graphics::parse_dxbc(g_sh_ps_color, sizeof(g_sh_ps_color));
    ASSERT_TRUE(signature.valid());
    ASSERT_EQ(signature.output_signature.size(), 1u);
    const auto& output_signature = signature.output_signature.front();
    const auto ps = so_dxbc({
        0x00000050u, 20u, 0x04001858u, 0x00107000u, 0u, 0x00005555u,
        0x03000065u, 0x001020F2u, 0u,
        (10u << 24) | static_cast<u32>(Sm4Opcode::LD), 0x001020F2u, 0u,
        0x00004002u, 0u, 0u, 0u, 0u, 0x00107E46u, 0u,
        (1u << 24) | static_cast<u32>(Sm4Opcode::RET)},
        {}, {{output_signature.semantic_name.c_str(), output_signature.semantic_index,
              output_signature.system_value_type, output_signature.component_type,
              output_signature.register_num, output_signature.component_mask}});
    const auto cs = so_dxbc({
        0x00050050u, 24u,
        0x0400189Cu, 0x0011E000u, 0u, 0x00005555u,  // dcl_uav_typed_texture2d u0
        0x0400009Bu, 1u, 1u, 1u,                    // dcl_thread_group 1, 1, 1
        0x0D0000A4u, 0x0011E0F2u, 0u,               // store_uav_typed u0.xyzw,
        0x00004002u, 0u, 0u, 0u, 0u,                //   l(0, 0, 0, 0),
        0x00004002u, 0u, 0u, 0x3F800000u, 0x3F800000u,  // l(0, 0, 1, 1)
        0x0100003Eu}, {}, {});
    using d3d12_dual_source::fullscreen_vs;
    ASSERT_TRUE(h->memory.write_bytes(kShader, fullscreen_vs, sizeof(fullscreen_vs)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPs, ps.data(), ps.size()).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kCs, cs.data(), cs.size()).is_ok());
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(fullscreen_vs));
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, ps.size());
    h->w32(kDesc + gl.BlendState_RenderTarget +
           layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()].RenderTargetWriteMask,
           D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, ~0u);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, kFormat);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, compute_root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kCs);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, cs.size());
    const GuestAddr compute_pso = h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(compute_pso, 0u);

    const auto& view = layout::D3D12_VIEWPORT[GetParam()];
    h->zero(kView, view.size);
    h->w32(kView + view.Width, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + view.Height, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + view.MaxDepth, std::bit_cast<u32>(1.f));
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->zero(kLeft, rect.size);
    h->zero(kRight, rect.size);
    h->w32(kLeft + rect.right, kExtent / 2);
    h->w32(kLeft + rect.bottom, kExtent);
    h->w32(kRight + rect.left, kExtent / 2);
    h->w32(kRight + rect.right, kExtent);
    h->w32(kRight + rect.bottom, kExtent);
    const std::array<float, 4> red{1, 0, 0, 1};
    ASSERT_TRUE(h->memory.write_bytes(kRed, reinterpret_cast<const u8*>(red.data()),
                                      sizeof(red)).is_ok());

    const auto& barrier = layout::D3D12_RESOURCE_BARRIER[GetParam()];
    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    enum class Between { Nothing, Unrelated, AliasTransition, AliasBarrier, Attached, Compute };
    struct ProfileRestore {
        bool was_enabled{fp::enabled()};
        ~ProfileRestore() { fp::set_enabled_for_testing(was_enabled); }
    } profile_restore;
    fp::set_enabled_for_testing(true);
    std::array<u64, 6> counts{};
    for (const Between kind : {Between::Nothing, Between::Unrelated, Between::AliasTransition,
                               Between::AliasBarrier, Between::Attached, Between::Compute}) {
        SCOPED_TRACE(static_cast<u32>(kind));
        h->zero(kDesc, hd.size);
        h->w64(kDesc + hd.SizeInBytes, 2 * kPlacement);
        h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
        h->w32(kDesc + hd.Flags, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES);
        const GuestAddr heap = h->made(h->com(dev, DeviceSlot::CreateHeap,
            {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
        ASSERT_NE(heap, 0u);
        const auto placed = [&](u64 offset) {
            h->zero(kDesc, rd.size);
            h->w32(kDesc + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE2D);
            h->w64(kDesc + rd.Width, kExtent);
            h->w32(kDesc + rd.Height, kExtent);
            EXPECT_TRUE(h->memory.write_u16(kDesc + rd.DepthOrArraySize, 1).is_ok());
            EXPECT_TRUE(h->memory.write_u16(kDesc + rd.MipLevels, 1).is_ok());
            h->w32(kDesc + rd.Format, kFormat);
            h->w32(kDesc + rd.SampleDesc_Count, 1);
            h->w32(kDesc + rd.Flags, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            return h->made(h->com(dev, DeviceSlot::CreatePlacedResource,
                {{heap}, Harness::wide(offset), {kDesc}, {kTarget}, {0},
                 {h->iid(IID_ID3D12RESOURCE)}, {kOut}}));
        };
        const GuestAddr target = placed(0);
        const GuestAddr alias = placed(0);  // the same bytes as the target
        const GuestAddr disjoint = placed(kPlacement);
        ASSERT_NE(target, 0u);
        ASSERT_NE(alias, 0u);
        ASSERT_NE(disjoint, 0u);
        const GuestAddr other = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, kTarget,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, kExtent, kExtent, kFormat,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        const GuestAddr source = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, kTarget,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, kFormat,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        const GuestAddr data = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, kUav,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, kFormat,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const GuestAddr output = h->buffer(dev, D3D12_HEAP_TYPE_READBACK, kCopyDest,
                                          kPitch * kExtent);
        ASSERT_NE(other, 0u);
        ASSERT_NE(source, 0u);
        ASSERT_NE(data, 0u);
        const u32 rtv_increment = static_cast<u32>(h->com(dev,
            DeviceSlot::GetDescriptorHandleIncrementSize, {{D3D12_DESCRIPTOR_HEAP_TYPE_RTV}}));
        const u64 src_rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false));
        const u64 dst_rtv = src_rtv + rtv_increment;
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{source}, {0}, {src_rtv}});
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{target}, {0}, {dst_rtv}});
        h->write_ptr(kRtv, dst_rtv);
        const u32 increment = static_cast<u32>(h->com(dev,
            DeviceSlot::GetDescriptorHandleIncrementSize,
            {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
        const GuestAddr views = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, true);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{source}, {0}, {h->cpu_start(views)}});
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{data}, {0}, {h->cpu_start(views) + increment}});
        (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                     {{data}, {0}, {0}, {h->cpu_start(views) + 2u * increment}});

        const GuestAddr list = h->list(dev, pso);
        h->write_ptr(kArray, views);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{src_rtv}, {kRed}, {0}, {0}});
        h->transition(list, source, kTarget, kPixel);
        if (kind == Between::Compute) {
            // No barrier between the dispatch and the pass: the texel is
            // read only after the UAV -> SRV transition inside it.
            (void)h->com(list, GraphicsCommandListSlot::SetPipelineState, {{compute_pso}});
            (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature,
                         {{compute_root}});
            (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                         {{0}, Harness::wide(h->gpu_start(views) + 2u * increment)});
            (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
            (void)h->com(list, GraphicsCommandListSlot::SetPipelineState, {{pso}});
        }
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(views))});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtv}, {0}, {0}});
        const auto draw = [&](GuestAddr scissor) {
            (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {scissor}});
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{3}, {1}, {0}, {0}});
        };
        draw(kLeft);
        switch (kind) {
        case Between::Nothing: break;
        case Between::Unrelated: h->transition(list, other, kTarget, kPixel); break;
        case Between::AliasTransition: h->transition(list, alias, kTarget, kPixel); break;
        case Between::AliasBarrier:
            h->zero(kDesc, barrier.size);
            h->w32(kDesc + barrier.Type, D3D12_RESOURCE_BARRIER_TYPE_ALIASING);
            h->write_ptr(kDesc + barrier.Aliasing_pResourceBefore, alias);
            h->write_ptr(kDesc + barrier.Aliasing_pResourceAfter, disjoint);
            (void)h->com(list, GraphicsCommandListSlot::ResourceBarrier, {{1}, {kDesc}});
            break;
        case Between::Attached:
            h->transition(list, target, kTarget, kPixel);
            h->transition(list, target, kPixel, kTarget);
            break;
        case Between::Compute:
            h->transition(list, data, kUav, kPixel);
            (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                         {{0}, Harness::wide(h->gpu_start(views) + increment)});
            break;
        }
        draw(kRight);
        h->transition(list, target, kTarget, kCopySource);
        h->copy_to_footprint(list, output, target, kFormat, kExtent, kExtent);
        (void)fp::take();
        h->run(dev, queue, list);
        counts[static_cast<usize>(kind)] =
            fp::take().counters[static_cast<usize>(fp::Counter::RenderEncoders)];
        const auto pixels = h->read_back(output, kPitch * kExtent);
        for (u32 y = 0; y < kExtent; ++y) {
            for (u32 x = 0; x < kExtent; ++x) {
                u32 pixel;
                std::memcpy(&pixel, pixels.data() + y * kPitch + x * 4, 4);
                EXPECT_EQ(pixel, kind == Between::Compute && x >= kExtent / 2
                                     ? 0xffff0000u : 0xff0000ffu) << x << ',' << y;
            }
        }
    }
    const auto at = [&](Between kind) { return counts[static_cast<usize>(kind)]; };
    ASSERT_GT(at(Between::Nothing), 0u);
    EXPECT_EQ(at(Between::Unrelated), at(Between::Nothing));
    EXPECT_EQ(at(Between::AliasTransition), at(Between::Nothing) + (precise ? 0u : 1u));
    EXPECT_EQ(at(Between::AliasBarrier), at(Between::Nothing) + 1u);
    EXPECT_EQ(at(Between::Attached), at(Between::Nothing) + 1u);
    EXPECT_EQ(at(Between::Compute), at(Between::Nothing) + (precise ? 0u : 1u));
}

/// DiscardResource, then a shader write the backend cannot see (a UAV in a
/// descriptor heap), then a pass that draws elsewhere in the same target: the
/// pass loads what the shader wrote. Learn (DiscardResource): only the
/// contents at the call become undefined. The UAV state is entered by a
/// transition out of RENDER_TARGET, or held since a compute-list-style discard
/// in UNORDERED_ACCESS.
TEST_P(D3D12MetalTest, AShaderWriteAfterADiscardIsLoadedByTheNextPass) {
    using namespace ::vitreo::graphics::dxbc_spirv_detail;
    constexpr u32 kExtent = 64;
    constexpr u32 kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr u32 kPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr GuestAddr kCs = kShader + 0x2000;
    constexpr GuestAddr kColor = kData + 0x170C0;
    constexpr GuestAddr kRect = kData + 0x17100;
    constexpr u32 kTarget = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr u32 kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const GuestAddr dev = h->device(), queue = h->queue(dev);

    RootSignatureDesc rs;
    RootDescriptorRange range;
    range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range.num_descriptors = 1;
    RootParameter parameter;
    parameter.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.ranges.push_back(range);
    rs.parameters.push_back(parameter);
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_NE(root, 0u);
    // u0[0, 0] = (0, 0, 1, 1).
    const auto cs = so_dxbc({
        0x00050050u, 24u,
        0x0400189Cu, 0x0011E000u, 0u, 0x00005555u,  // dcl_uav_typed_texture2d u0
        0x0400009Bu, 1u, 1u, 1u,                    // dcl_thread_group 1, 1, 1
        0x0D0000A4u, 0x0011E0F2u, 0u,               // store_uav_typed u0.xyzw,
        0x00004002u, 0u, 0u, 0u, 0u,                //   l(0, 0, 0, 0),
        0x00004002u, 0u, 0u, 0x3F800000u, 0x3F800000u,  // l(0, 0, 1, 1)
        0x0100003Eu}, {}, {});
    ASSERT_TRUE(h->memory.write_bytes(kCs, cs.data(), cs.size()).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kCs);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, cs.size());
    const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);
    const float red[4] = {1, 0, 0, 1};
    const i32 rect[4] = {8, 8, 16, 16};  // in the tile that holds texel 0, 0
    ASSERT_TRUE(h->memory.write_bytes(kColor, reinterpret_cast<const u8*>(red), sizeof(red)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kRect, reinterpret_cast<const u8*>(rect), sizeof(rect)).is_ok());

    for (const bool discard_in_uav : {false, true}) {
        SCOPED_TRACE(discard_in_uav);
        const GuestAddr target = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, kTarget,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, kExtent, kExtent, kFormat,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const GuestAddr output = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                           D3D12_RESOURCE_STATE_COPY_DEST, kPitch * kExtent);
        const u64 rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false));
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{target}, {0}, {rtv}});
        const GuestAddr views = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
        (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                     {{target}, {0}, {0}, {h->cpu_start(views)}});
        const GuestAddr list = h->list(dev, pso);
        h->write_ptr(kArray, views);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(views))});
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kColor}, {0}, {0}});
        if (discard_in_uav) h->transition(list, target, kTarget, kUav);
        (void)h->com(list, GraphicsCommandListSlot::DiscardResource, {{target}, {0}});
        if (!discard_in_uav) h->transition(list, target, kTarget, kUav);
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, target, kUav, kTarget);
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kColor}, {1}, {kRect}});
        h->transition(list, target, kTarget, D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, output, target, kFormat, kExtent, kExtent);
        h->run(dev, queue, list);
        const auto pixels = h->read_back(output, kPitch * kExtent);
        u32 written = 0, drawn = 0;
        std::memcpy(&written, pixels.data(), 4);
        std::memcpy(&drawn, pixels.data() + 8 * kPitch + 8 * 4, 4);
        EXPECT_EQ(written, 0xffff0000u) << std::hex << written;
        EXPECT_EQ(drawn, 0xff0000ffu) << std::hex << drawn;
    }
}

enum class CullDistanceOp { Move, Select, Multiply, Branch };

/// o0 = v0 (SV_Position), o1.x is the cull expression.
std::vector<u8> cull_vertex_shader(std::optional<float> immediate = {}, bool saturate = false,
                                   CullDistanceOp op = CullDistanceOp::Move,
                                   float when_zero = 0.f, u32 steps = 0, bool dependent_reads = false,
                                   bool fixed_root = false, bool separate_instances = false,
                                   bool step_probe = false, bool volatile_probe = false) {
    std::vector<u32> tokens{
        dependent_reads ? 0x00010050u : 0x00010040u, 0u,
        0x0300005Fu, 0x001010F2u, 0u,              // dcl_input v0.xyzw
        0x0300005Fu, 0x00101012u, 1u,              // dcl_input v1.x
        0x04000067u, 0x001020F2u, 0u, 1u,          // dcl_output_siv o0, position
        0x04000067u, 0x00102012u, 1u, 3u,          // dcl_output_siv o1.x, cull
        0x05000036u, 0x001020F2u, 0u, 0x00101E46u, 0u,  // mov o0, v0
    };
    const u32 modifier = saturate ? 0x2000u : 0u;
    if (op == CullDistanceOp::Branch) {
        tokens.insert(tokens.end() - 5, {0x02000068u, separate_instances ? 6u : fixed_root ? 3u : 2u});
        if (separate_instances) {
            tokens.insert(tokens.end() - 5, {0x04000060u, 0x00101012u, 2u, 8u}); // SV_InstanceID
        }
        if (step_probe) tokens.insert(tokens.end() - 5, {0x0300005Fu, 0x00101012u, 3u});
        if (dependent_reads) {
            tokens.insert(tokens.end() - 5, {0x030000A1u, 0x00107000u, 0u}); // dcl_resource_raw t0
        }
        // mov r0.x, v1.x
        tokens.insert(tokens.end(), {0x05000036u, 0x00100012u, 0u, 0x0010100Au, 1u});
        for (u32 step = 0; step < steps; ++step) {
            // mul r0.x, r0.x, abs(r0.x), preserving the fixture's +/-1 inputs.
            tokens.insert(tokens.end(),
                {0x08000038u, 0x00100012u, 0u, 0x0010000Au, 0u, 0x8010000Au, 0x81u, 0u});
        }
        if (dependent_reads) {
            // Read a chain of byte offsets within the draw's root SRV.
            if (fixed_root) {
                // The instance input carries its 4 KiB region in its
                // mantissa. All draws share the same t0 binding.
                tokens.insert(tokens.end(),
                    {0x07000001u, 0x00100012u, 2u, 0x0010100Au, 1u, 0x00004001u, 0x007FF000u});
            }
            if (separate_instances) {
                // Place the two instances in separate halves independently of cull sign.
                tokens.insert(tokens.end(), {
                    0x07000020u, 0x00100022u, 2u, 0x0010100Au, 2u, 0x00004001u, 1u,
                    0x09000037u, 0x00100022u, 2u, 0x00100556u, 2u,
                    0x00004001u, 0x3F000000u, 0x00004001u, 0xBF000000u,
                    0x09000032u, 0x00100042u, 2u, 0x0010100Au, 0u,
                    0x00004001u, 0x3F000000u, 0x00100556u, 2u,
                    // Original StartInstance is even in this test. Rebasing
                    // a second-only survivor must not make it odd.
                    0x08000000u | ::vitreo::graphics::dxbc_vitreo_ext::kOpDrawParam,
                    0x00004E46u, 1u, 1u, 1u, 1u, 0x00100082u, 2u,
                    0x07000001u, 0x00100082u, 2u, 0x00100FF6u, 2u, 0x00004001u, 1u,
                    0x09000037u, 0x00100042u, 2u, 0x00100FF6u, 2u,
                    0x00004001u, 0x40000000u, 0x00100AA6u, 2u,
                });
                if (volatile_probe) {
                    tokens.insert(tokens.end(), {0x05000036u, 0x00102012u, 0u, 0x00100AA6u, 2u});
                } else {
                    // Position has its own five vector loads and dependent
                    // float4 recurrence. The subpixel displacement preserves
                    // the fixture's known color and depth pixels.
                    tokens.insert(tokens.end(), {
                        0x05000036u, 0x00100012u, 3u, 0x00004001u, 16u,
                        0x05000036u, 0x001000F2u, 4u, 0x00101E46u, 0u,
                    });
                    for (u32 read = 0; read < 5; ++read) {
                        tokens.insert(tokens.end(), {
                            0x07000001u, 0x00100012u, 3u, 0x0010000Au, 3u, 0x00004001u, 4080u,
                            0x07000057u, 0x00100012u, 3u, 0x0010000Au, 3u, 0x0010000Au, 2u,
                            0x070000A5u, 0x001000F2u, 3u, 0x0010000Au, 3u, 0x00107E46u, 0u,
                            0x05000056u, 0x001000F2u, 5u, 0x00100E46u, 3u,
                            0x09000032u, 0x001000F2u, 4u, 0x00100396u, 4u,
                            0x00004001u, 0x3E000000u, 0x00100E46u, 5u,
                        });
                    }
                    for (u32 step = 0; step < std::min(steps, 32u); ++step) {
                        tokens.insert(tokens.end(), {
                            0x09000032u, 0x001000F2u, 4u, 0x00100396u, 4u,
                            0x00004001u, 0x3F400000u, 0x00101E46u, 0u,
                        });
                    }
                    tokens.insert(tokens.end(), {
                        0x09000032u, step_probe ? 0x00100042u : 0x00102012u,
                        step_probe ? 2u : 0u, 0x0010000Au, 4u,
                        0x00004001u, 0x33800000u, 0x00100AA6u, 2u,
                    });
                    if (step_probe) {
                        tokens.insert(tokens.end(), {
                            0x09000037u, 0x00102012u, 0u, 0x0010100Au, 3u,
                            0x00100AA6u, 2u, 0x00004001u, 0x40000000u,
                        });
                    }
                }
            }
            if (volatile_probe) {
                tokens.insert(tokens.end(), {
                    0x070000A5u, 0x00100012u, 1u, 0x00004001u, 0u, 0x00107006u, 0u,
                    0x07000057u, 0x00100012u, 0u, 0x0010000Au, 0u, 0x0010000Au, 1u,
                });
            } else {
                tokens.insert(tokens.end(), {0x05000036u, 0x00100012u, 1u, 0x00004001u, 0u});
                for (u32 read = 0; read < 5; ++read) {
                    tokens.insert(tokens.end(),
                        {0x07000001u, 0x00100012u, 1u, 0x0010000Au, 1u, 0x00004001u, 4092u});
                    if (fixed_root) {
                        tokens.insert(tokens.end(),
                            {0x07000057u, 0x00100012u, 1u, 0x0010000Au, 1u, 0x0010000Au, 2u});
                    }
                    tokens.insert(tokens.end(),
                        {0x070000A5u, 0x00100012u, 1u, 0x0010000Au, 1u, 0x00107006u, 0u});
                }
                // The fixture stores zero in the sign bit. The loaded bits still
                // participate in the cull predicate and cannot be folded away.
                tokens.insert(tokens.end(),
                    {0x07000001u, 0x00100012u, 1u, 0x0010000Au, 1u, 0x00004001u, 0x80000000u,
                     0x07000057u, 0x00100012u, 0u, 0x0010000Au, 0u, 0x0010000Au, 1u});
            }
        }
        tokens.insert(tokens.end(), {
            0x07000031u, 0x00100022u, 0u, 0x0010000Au, 0u, 0x00004001u, 0u, // lt r0.y, r0.x, l(0)
            0x0304001Fu, 0x0010001Au, 0u,                  // if_nz r0.y
            0x05000036u, 0x00100012u, 1u, 0x00004001u, 0xBF800000u, // mov r1.x, l(-1)
            0x01000012u,                                    // else
            0x05000036u, 0x00100012u, 1u, 0x00004001u, 0x3F800000u, // mov r1.x, l(1)
            0x01000015u,                                    // endif
            0x05000036u, 0x00102012u, 1u, 0x0010000Au, 1u, // mov o1.x, r1.x
        });
    } else if (op == CullDistanceOp::Select) {
        // movc o1.x, v1.x, l(immediate), l(when_zero)
        tokens.insert(tokens.end(), {0x09000037u | modifier, 0x00102012u, 1u, 0x0010100Au, 1u,
                                    0x00004001u, std::bit_cast<u32>(immediate.value()),
                                    0x00004001u, std::bit_cast<u32>(when_zero)});
    } else if (op == CullDistanceOp::Multiply) {
        // mul o1.x, v1.x, l(immediate)
        tokens.insert(tokens.end(), {0x07000038u | modifier, 0x00102012u, 1u, 0x0010100Au, 1u,
                                    0x00004001u, std::bit_cast<u32>(immediate.value())});
    } else {
        // mov o1.x, v1.x or l(immediate)
        tokens.insert(tokens.end(), {0x05000036u | modifier, 0x00102012u, 1u,
                                    immediate ? 0x00004001u : 0x0010100Au,
                                    immediate ? std::bit_cast<u32>(*immediate) : 1u});
    }
    tokens.push_back(0x0100003Eu);
    tokens[1] = static_cast<u32>(tokens.size());
    if (step_probe) {
        return so_dxbc(tokens,
                       {{"POSITION", 0, 0, 3, 0, 0xF}, {"CULLIN", 0, 0, 3, 1, 0x1},
                        {"SV_InstanceID", 0, 8, 1, 2, 0x1}, {"STEPPROBE", 0, 0, 3, 3, 0x1}},
                       {{"SV_Position", 0, 1, 3, 0, 0xF},
                        {"SV_CullDistance", 0, 3, 3, 1, 0x1}});
    }
    if (separate_instances) {
        return so_dxbc(tokens,
                       {{"POSITION", 0, 0, 3, 0, 0xF}, {"CULLIN", 0, 0, 3, 1, 0x1},
                        {"SV_InstanceID", 0, 8, 1, 2, 0x1}},
                       {{"SV_Position", 0, 1, 3, 0, 0xF},
                        {"SV_CullDistance", 0, 3, 3, 1, 0x1}});
    }
    return so_dxbc(tokens,
                   {{"POSITION", 0, 0, 3, 0, 0xF}, {"CULLIN", 0, 0, 3, 1, 0x1}},
                   {{"SV_Position", 0, 1, 3, 0, 0xF},
                    {"SV_CullDistance", 0, 3, 3, 1, 0x1}});
}

std::vector<u8> typed_cull_vertex_shader() {
    using ::vitreo::graphics::dxbc_spirv_detail::Sm4Opcode;
    std::vector<u32> tokens{
        0x00010051u, 0u,
        0x0300005Fu, 0x001010F2u, 0u,
        0x0300005Fu, 0x00101012u, 1u,
        0x04000067u, 0x001020F2u, 0u, 1u,
        0x04000067u, 0x00102012u, 1u, 3u,
        0x07000858u, 0x00307E46u, 0u, 0u, UINT32_MAX, 0x00005555u, 0u,
        0x02000068u, 5u,
    };
    const auto emit = [&](Sm4Opcode op, std::initializer_list<u32> args) {
        tokens.push_back((static_cast<u32>(args.size() + 1u) << 24u) | static_cast<u32>(op));
        tokens.insert(tokens.end(), args);
    };
    // Use four typed rows for the position transform. The fifth read
    // perturbs x by less than one pixel without changing analytical coverage.
    for (u32 lane = 0; lane < 4; ++lane) {
        emit(Sm4Opcode::LD, {0x001000F2u, 1u, 0x00004001u, lane, 0x00207E46u, 0u, 0u});
        emit(Sm4Opcode::DP4, {0x00100002u | (0x10u << lane), 2u, 0x00100E46u, 1u, 0x00101E46u, 0u});
    }
    emit(Sm4Opcode::LD, {0x001000F2u, 3u, 0x00004001u, 4u, 0x00207E46u, 0u, 0u});
    for (u32 step = 0; step < 20; ++step) {
        emit(Sm4Opcode::MAD, {0x001000F2u, 3u, 0x00100396u, 3u, 0x00004001u, 0x3E800000u,
                             0x00101E46u, 0u});
    }
    emit(Sm4Opcode::MOV, {0x001020F2u, 0u, 0x00100E46u, 2u});
    emit(Sm4Opcode::MAD, {0x00102012u, 0u, 0x0010000Au, 3u, 0x00004001u, 0x35800000u,
                         0x0010000Au, 2u});

    // A separate data-dependent chain determines cull magnitude. The test
    // supplies positive magnitudes, leaving the sign on the IA input exact.
    emit(Sm4Opcode::MOV, {0x00100012u, 0u, 0x00004001u, 4u});
    emit(Sm4Opcode::MOV, {0x001000F2u, 4u, 0x00004001u, 0x3F800000u});
    for (u32 read = 0; read < 6; ++read) {
        emit(Sm4Opcode::LD, {0x001000F2u, 1u, 0x0010000Au, 0u, 0x00207E46u, 0u, 0u});
        if (read < 5) emit(Sm4Opcode::FTOU, {0x00100012u, 0u, 0x0010000Au, 1u});
        emit(Sm4Opcode::MAD, {0x001000F2u, 4u, 0x00100396u, 4u, 0x00004001u, 0x3E000000u,
                             0x00100E46u, 1u});
    }
    emit(Sm4Opcode::MUL, {0x00102012u, 1u, 0x0010100Au, 1u, 0x00100AA6u, 4u});
    emit(Sm4Opcode::RET, {});
    tokens[1] = static_cast<u32>(tokens.size());
    return so_dxbc(tokens, {{"POSITION", 0, 0, 3, 0, 0xF}, {"CULLIN", 0, 0, 3, 1, 0x1}},
                   {{"SV_Position", 0, 1, 3, 0, 0xF}, {"SV_CullDistance", 0, 3, 3, 1, 0x1}});
}

/// cull_vertex_shader with SV_ClipDistance beside the cull distance in the
/// same register: o1.x cull = v1.x, o1.y clip = v1.y.
std::vector<u8> cull_clip_vertex_shader() {
    const std::vector<u32> tokens{
        0x00010040u, 31u,
        0x0300005Fu, 0x001010F2u, 0u,              // dcl_input v0.xyzw
        0x0300005Fu, 0x00101032u, 1u,              // dcl_input v1.xy
        0x04000067u, 0x001020F2u, 0u, 1u,          // dcl_output_siv o0, position
        0x04000067u, 0x00102012u, 1u, 3u,          // dcl_output_siv o1.x, cull
        0x04000067u, 0x00102022u, 1u, 2u,          // dcl_output_siv o1.y, clip
        0x05000036u, 0x001020F2u, 0u, 0x00101E46u, 0u,  // mov o0, v0
        0x05000036u, 0x00102032u, 1u, 0x00101046u, 1u,  // mov o1.xy, v1.xyxx
        0x0100003Eu,
    };
    return so_dxbc(tokens,
                   {{"POSITION", 0, 0, 3, 0, 0xF}, {"CULLIN", 0, 0, 3, 1, 0x3}},
                   {{"SV_Position", 0, 1, 3, 0, 0xF},
                    {"SV_CullDistance", 0, 3, 3, 1, 0x1},
                    {"SV_ClipDistance", 0, 2, 3, 1, 0x2}});
}

/// o0 = (0,0,0,1), o1 = SV_VertexID.xxxx. The same vs_4_0 the stream-output
/// contract test streams: each TEXCOORD0 component is that vertex id.
std::vector<u8> so_point_vertex_shader() {
    const std::vector<u32> tokens{
        0x00010040u, 31u,       0x04000060u, 0x00101012u, 0u, 6u,         0x04000067u,
        0x001020F2u, 0u,        1u,          0x03000065u, 0x001020F2u,    1u,
        0x03000065u, 0x00102032u, 2u,        0x08000036u, 0x001020F2u,    0u,
        0x00004002u, 0u,        0u,          0u,          0x3F800000u,    0x05000036u,
        0x001020F2u, 1u,        0x00101006u, 0u,          0x05000036u,    0x00102032u,
        2u,          0x00101006u, 0u,        0x0100003Eu,
    };
    return so_dxbc(tokens, {{"SV_VertexID", 0, 6, 1, 0, 0x1}},
                   {{"SV_Position", 0, 1, 3, 0, 0xF},
                    {"TEXCOORD", 0, 0, 3, 1, 0xF},
                    {"TEXCOORD", 1, 0, 3, 2, 0x3}});
}

// d3d12.h: D3D12_STREAM_OUTPUT_BUFFER_VIEW::SizeInBytes is UINT64. Learn
// ("Stream Output Counters"): BufferFilledSize is a 32-bit byte count, and a
// primitive that does not fit is not written. The buffer is reserved, 8 GiB
// plus one tile, with that single tile mapped at 4 GiB. The view starts on
// the tile and its capacity is 4 GiB + 32. Those low 32 bits are 32, which
// cannot hold one 48-byte triangle; the UINT64 capacity can. The filled-size
// word written for the triangle is 48.
TEST_P(D3D12MetalTest, StreamOutputRecordsABufferLargerThanFourGiB) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.supports_tiled_resources()) {
        GTEST_SKIP() << "no placement sparse buffers";
    }
    constexpr u64 kFourGiB = 0x100000000ull;
    constexpr u64 kTile = 65536ull;
    constexpr u64 kWidth = kFourGiB * 2ull + kTile;
    constexpr u64 kAt = kFourGiB;
    constexpr u64 kCapacity = kFourGiB + 32ull;
    constexpr u32 kStride = 16u;
    constexpr u32 kVertices = 3u;
    constexpr u32 kBytes = kVertices * kStride;
    static_assert(kCapacity > 0xFFFFFFFFull);
    static_assert(static_cast<u32>(kCapacity) < kBytes);
    static_assert(kAt + kCapacity <= kWidth);
    if (device.max_buffer_length() < kWidth) {
        GTEST_SKIP() << "Metal cannot address an 8 GiB buffer";
    }

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const std::vector<u8> vs = so_point_vertex_shader();
    ASSERT_TRUE(h->memory.write_bytes(kShader, vs.data(), vs.size()).is_ok());

    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    constexpr GuestAddr kName = kData + 0x18000;
    constexpr GuestAddr kEntry = kData + 0x18100;
    constexpr GuestAddr kStrideAt = kData + 0x18200;
    constexpr GuestAddr kView = kData + 0x18300;
    ASSERT_TRUE(h->memory.write_bytes(kName, reinterpret_cast<const u8*>("TEXCOORD"), 9)
                    .is_ok());
    const auto& entry = layout::D3D12_SO_DECLARATION_ENTRY[GetParam()];
    h->zero(kEntry, entry.size);
    h->w32(kEntry + entry.Stream, 0);
    h->write_ptr(kEntry + entry.SemanticName, kName);
    h->w32(kEntry + entry.SemanticIndex, 0);
    ASSERT_TRUE(h->memory.write_u8(kEntry + entry.StartComponent, 0).is_ok());
    ASSERT_TRUE(h->memory.write_u8(kEntry + entry.ComponentCount, 4).is_ok());
    ASSERT_TRUE(h->memory.write_u8(kEntry + entry.OutputSlot, 0).is_ok());
    h->w32(kStrideAt, kStride);

    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, vs.size());
    h->write_ptr(kDesc + gl.StreamOutput_pSODeclaration, kEntry);
    h->w32(kDesc + gl.StreamOutput_NumEntries, 1);
    h->write_ptr(kDesc + gl.StreamOutput_pBufferStrides, kStrideAt);
    h->w32(kDesc + gl.StreamOutput_NumStrides, 1);
    h->w32(kDesc + gl.StreamOutput_RasterizedStream, D3D12_SO_NO_RASTERIZED_STREAM);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
    h->w64(kDesc2 + rd.Width, kWidth);
    h->w32(kDesc2 + rd.Height, 1);
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    const GuestAddr data =
        h->made(h->com(dev, DeviceSlot::CreateReservedResource,
                       {{kDesc2},
                        {D3D12_RESOURCE_STATE_COPY_DEST},
                        {0},
                        {h->iid(IID_ID3D12RESOURCE)},
                        {kOut}}));
    const u64 data_va = h->gpu_va(data);
    ASSERT_NE(data_va, 0u);
    ASSERT_EQ(data_va % kTile, 0u);

    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, kTile);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
    const GuestAddr heap_mem =
        h->made(h->com(dev, DeviceSlot::CreateHeap,
                       {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
    constexpr GuestAddr kCoord = kData + 0x18400;
    constexpr GuestAddr kRegion = kData + 0x18440;
    constexpr GuestAddr kFlag = kData + 0x18480;
    constexpr GuestAddr kHeapOff = kData + 0x184C0;
    h->w32(kCoord + 0, static_cast<u32>(kAt / kTile));
    h->w32(kCoord + 4, 0);
    h->w32(kCoord + 8, 0);
    h->w32(kCoord + 12, 0);
    h->w32(kRegion + 0, 1);
    h->w32(kRegion + 4, 0);
    h->w32(kRegion + 8, 0);
    h->w32(kRegion + 12, 0);
    h->w32(kFlag, D3D12_TILE_RANGE_FLAG_NONE);
    h->w32(kHeapOff, 0);
    EXPECT_EQ(h->com(queue, CommandQueueSlot::UpdateTileMappings,
                     {{data},
                      {1},
                      {kCoord},
                      {kRegion},
                      {heap_mem},
                      {1},
                      {kFlag},
                      {kHeapOff},
                      {0},
                      {D3D12_TILE_MAPPING_FLAG_NONE}}),
              0u);

    const GuestAddr upload = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 128);
    const GuestAddr filled = h->buffer(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr readback = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 128);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    h->w32(mapped, 0);
    for (u32 i = 0; i < kTile && i < 16u; ++i) {
        h->w32(mapped + 64u + i * 4u, 0xA5A5A5A5u);
    }
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

    const auto& view = layout::D3D12_STREAM_OUTPUT_BUFFER_VIEW[GetParam()];
    h->zero(kView, view.size);
    h->w64(kView + view.BufferLocation, data_va + kAt);
    h->w64(kView + view.SizeInBytes, kCapacity);
    h->w64(kView + view.BufferFilledSizeLocation, h->gpu_va(filled));

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{filled}, Harness::wide(0), {upload}, Harness::wide(0),
                  Harness::wide(4)});
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{data}, Harness::wide(kAt), {upload}, Harness::wide(64),
                  Harness::wide(64)});
    h->transition(list, filled, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_STREAM_OUT);
    h->transition(list, data, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_STREAM_OUT);
    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
    (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                 {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
    EXPECT_EQ(h->com(list, GraphicsCommandListSlot::SOSetTargets,
                     {{0}, {1}, {kView}}),
              S_OK);
    EXPECT_EQ(h->com(list, GraphicsCommandListSlot::DrawInstanced,
                     {{kVertices}, {1}, {0}, {0}}),
              S_OK);
    h->transition(list, filled, D3D12_RESOURCE_STATE_STREAM_OUT,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->transition(list, data, D3D12_RESOURCE_STATE_STREAM_OUT,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {data}, Harness::wide(kAt),
                  Harness::wide(64)});
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(64), {filled}, Harness::wide(0),
                  Harness::wide(4)});
    h->run(dev, queue, list);

    const std::vector<u8> out = h->read_back(readback, 68);
    for (u32 vertex = 0; vertex < kVertices; ++vertex) {
        for (u32 component = 0; component < 4u; ++component) {
            u32 word = 0;
            std::memcpy(&word, out.data() + (vertex * 4u + component) * 4u, 4);
            EXPECT_EQ(word, vertex) << vertex << " " << component;
        }
    }
    for (u32 i = kBytes / 4u; i < 16u; ++i) {
        u32 word = 0;
        std::memcpy(&word, out.data() + i * 4u, 4);
        EXPECT_EQ(word, 0xA5A5A5A5u) << "byte " << i * 4u;
    }
    u32 filled_bytes = 0;
    std::memcpy(&filled_bytes, out.data() + 64, 4);
    EXPECT_EQ(filled_bytes, kBytes);
}

// Slots 0 through 8 are nine distinct input-assembler slots. Slot 8 is above
// the old 8-stream ceiling, and its buffer holds a colour that slot 0 does
// not. The covered pixels are that colour's UNORM8 encoding (DXGI: round half
// away from zero of the uploaded float times 255). A tenth distinct slot has
// no Metal buffer index and CreateGraphicsPipelineState fails.
TEST_P(D3D12MetalTest, DrawReadsAVertexFromInputSlotAboveSeven) {
    for (const u32 slots : {9u, 10u}) {
    SCOPED_TRACE(slots);
    const auto GetParamSlots = [slots] { return slots; };
    constexpr u32 kRt = 4;
    constexpr u32 kRow = 256;
    constexpr float kColor[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    const auto unorm8 = [](float value) {
        const double scaled = static_cast<double>(value) * 255.0;
        return static_cast<u32>(scaled + 0.5);
    };
    const u32 pixel = unorm8(kColor[0]) | (unorm8(kColor[1]) << 8) |
                      (unorm8(kColor[2]) << 16) | (unorm8(kColor[3]) << 24);
    ASSERT_NE(pixel, 0xFF000000u);

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    constexpr GuestAddr kVs = kShader;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kPosName = kData + 0x1A000;
    constexpr GuestAddr kColName = kData + 0x1A020;
    constexpr GuestAddr kTexName = kData + 0x1A040;
    constexpr GuestAddr kElements = kData + 0x1A100;
    constexpr GuestAddr kView = kData + 0x1A500;
    constexpr GuestAddr kScissor = kData + 0x1A540;
    constexpr GuestAddr kVb0 = kData + 0x1A580;
    constexpr GuestAddr kVb8 = kData + 0x1A5A0;
    constexpr GuestAddr kRtvSlot = kData + 0x1A5C0;
    constexpr GuestAddr kClear = kData + 0x1A5E0;
    ASSERT_TRUE(h->memory
                    .write_bytes(kVs, g_sh_vs_color, sizeof(g_sh_vs_color))
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPs, g_sh_ps_color, sizeof(g_sh_ps_color))
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPosName, reinterpret_cast<const u8*>("POSITION"), 9)
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kColName, reinterpret_cast<const u8*>("COLOR"), 6)
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kTexName, reinterpret_cast<const u8*>("TEXCOORD"), 9)
                    .is_ok());

    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    const auto write_elements = [&](u32 count) {
        h->zero(kElements, static_cast<usize>(il.size) * count);
        for (u32 index = 0; index < count; ++index) {
            const GuestAddr at = kElements + static_cast<GuestAddr>(il.size) * index;
            const GuestAddr name = index == 0 ? kPosName
                                   : index == 8 ? kColName
                                                : kTexName;
            const u32 format = index == 8 ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                          : DXGI_FORMAT_R32G32_FLOAT;
            h->write_ptr(at + il.SemanticName, name);
            h->w32(at + il.SemanticIndex, index == 8 || index == 0 ? 0u : index);
            h->w32(at + il.Format, format);
            h->w32(at + il.InputSlot, index);
            h->w32(at + il.AlignedByteOffset, 0);
            h->w32(at + il.InputSlotClass,
                   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA);
            h->w32(at + il.InstanceDataStepRate, 0);
        }
    };

    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    const auto fill_pso = [&](u32 elements) {
        h->zero(kDesc, gl.size);
        h->write_ptr(kDesc + gl.pRootSignature, root);
        h->write_ptr(kDesc + gl.VS_pShaderBytecode, kVs);
        h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(g_sh_vs_color));
        h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
        h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(g_sh_ps_color));
        const GuestAddr rt0 = kDesc + gl.BlendState_RenderTarget;
        h->w32(rt0 + blend.SrcBlend, D3D12_BLEND_ONE);
        h->w32(rt0 + blend.DestBlend, D3D12_BLEND_ZERO);
        h->w32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
        h->w32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
        h->w32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
        h->w32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
        h->w32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
        h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
        h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
        h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
        h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
        h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
        h->w32(kDesc + gl.InputLayout_NumElements, elements);
        h->w32(kDesc + gl.PrimitiveTopologyType,
               D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        h->w32(kDesc + gl.NumRenderTargets, 1);
        h->w32(kDesc + gl.RTVFormats, DXGI_FORMAT_R8G8B8A8_UNORM);
        h->w32(kDesc + gl.SampleDesc_Count, 1);
    };

    // Ten distinct slots: more than the nine Metal vertex buffer indices,
    // so the vertex shader pulls its inputs (dxbc_to_spirv_vertex_pull.cpp)
    // and the draw still reads slot 8.
    write_elements(GetParamSlots());
    fill_pso(GetParamSlots());
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt,
        DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr color_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        kRow * kRt);
    const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const u64 rtv = h->cpu_start(rtvs);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    h->write_ptr(kRtvSlot, rtv);
    const float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
    ASSERT_TRUE(h->memory
                    .write_bytes(kClear, reinterpret_cast<const u8*>(clear_rgba),
                                 sizeof(clear_rgba))
                    .is_ok());

    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    const auto put_f = [&](GuestAddr at, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        h->w32(at, bits);
    };
    put_f(kView + vp.TopLeftX, 0.f);
    put_f(kView + vp.TopLeftY, 0.f);
    put_f(kView + vp.Width, static_cast<float>(kRt));
    put_f(kView + vp.Height, static_cast<float>(kRt));
    put_f(kView + vp.MinDepth, 0.f);
    put_f(kView + vp.MaxDepth, 1.f);
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.left, 0);
    h->w32(kScissor + rect.top, 0);
    h->w32(kScissor + rect.right, kRt);
    h->w32(kScissor + rect.bottom, kRt);

    const float positions[3][2] = {{-1.f, -1.f}, {-1.f, 3.f}, {3.f, -1.f}};
    const GuestAddr position_buf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(position_buf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2),
                                 reinterpret_cast<const u8*>(positions),
                                 sizeof(positions))
                    .is_ok());
    (void)h->com(position_buf, ResourceSlot::Unmap, {{0}, {0}});
    float colors[3][4];
    for (auto& vertex : colors) {
        std::memcpy(vertex, kColor, sizeof(kColor));
    }
    const GuestAddr color_buf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(color_buf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2),
                                 reinterpret_cast<const u8*>(colors),
                                 sizeof(colors))
                    .is_ok());
    (void)h->com(color_buf, ResourceSlot::Unmap, {{0}, {0}});

    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];
    h->w64(kVb0 + vb.BufferLocation, h->gpu_va(position_buf));
    h->w32(kVb0 + vb.SizeInBytes, sizeof(positions));
    h->w32(kVb0 + vb.StrideInBytes, 8);
    h->w64(kVb8 + vb.BufferLocation, h->gpu_va(color_buf));
    h->w32(kVb8 + vb.SizeInBytes, sizeof(colors));
    h->w32(kVb8 + vb.StrideInBytes, 16);

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                 {{rtv}, {kClear}, {0}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
    (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects,
                 {{1}, {kScissor}});
    (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                 {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers,
                 {{0}, {1}, {kVb0}});
    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers,
                 {{8}, {1}, {kVb8}});
    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature,
                 {{root}});
    (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                 {{1}, {kRtvSlot}, {0}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::DrawInstanced,
                 {{3}, {1}, {0}, {0}});
    h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM,
                         kRt, kRt);
    h->run(dev, queue, list);

    const std::vector<u8> pixels = h->read_back(color_out, kRow * kRt);
    for (u32 y = 0; y < kRt; ++y) {
        for (u32 x = 0; x < kRt; ++x) {
            u32 got = 0;
            std::memcpy(&got, pixels.data() + y * kRow + x * 4u, 4);
            EXPECT_EQ(got, pixel) << "pixel " << x << "," << y
                                  << " (slot 8 colour; clear is 0xFF000000)";
        }
    }
    }
}

// IA_VERTEX_BUFFER of B5G6R5, B5G5R5A1, B4G4R4A4 and B8G8R8X8
// (d3d12_a41_format_sweep, WARP and RTX: s1 bit 0x2). Metal has no vertex
// format of them, so the vertex shader fetches and unpacks the element
// (vertex pulling). Learn DXGI_FORMAT: components are named from the lowest
// bits, B first; X8 is unused (alpha reads 1, D3D11.3 19.1.3.3). A covered
// pixel of the R8G8B8A8_UNORM target is each channel's UNORM8 encoding.
TEST_P(D3D12MetalTest, DrawPullsPackedVertexFormats) {
    struct Case {
        u32 format;
        u32 stride;
        u8 bytes[4];
        u32 pixel;  // R | G << 8 | B << 16 | A << 24
    };
    const auto px = [](u32 r, u32 g, u32 b, u32 a) {
        return r | (g << 8) | (b << 16) | (a << 24);
    };
    // B5G6R5 0x8408: R 16, G 32, B 8 -> 132, 130, 66 (n / (2^k - 1) * 255).
    // B5G5R5A1 0x4104: R 16, G 8, B 4, A 0. B4G4R4A4 0xC359: R 3, G 5, B 9,
    // A 12 (x 17). B8G8R8X8: bytes B, G, R, X.
    const Case cases[] = {
        {DXGI_FORMAT_B5G6R5_UNORM, 2, {0x08, 0x84, 0, 0}, px(132, 130, 66, 255)},
        {DXGI_FORMAT_B5G5R5A1_UNORM, 2, {0x04, 0x41, 0, 0}, px(132, 66, 33, 0)},
        {DXGI_FORMAT_B4G4R4A4_UNORM, 2, {0x59, 0xC3, 0, 0}, px(51, 85, 153, 204)},
        {DXGI_FORMAT_B8G8R8X8_UNORM, 4, {0x10, 0x20, 0x30, 0x00}, px(0x30, 0x20, 0x10, 255)},
    };
    constexpr u32 kRt = 4;
    constexpr u32 kRow = 256;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    constexpr GuestAddr kVs = kShader;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kPosName = kData + 0x1A000;
    constexpr GuestAddr kColName = kData + 0x1A020;
    constexpr GuestAddr kElements = kData + 0x1A100;
    constexpr GuestAddr kView = kData + 0x1A500;
    constexpr GuestAddr kScissor = kData + 0x1A540;
    constexpr GuestAddr kVbs = kData + 0x1A580;
    constexpr GuestAddr kRtvSlot = kData + 0x1A5C0;
    constexpr GuestAddr kClear = kData + 0x1A5E0;
    ASSERT_TRUE(h->memory.write_bytes(kVs, g_sh_vs_color, sizeof(g_sh_vs_color)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPs, g_sh_ps_color, sizeof(g_sh_ps_color)).is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPosName, reinterpret_cast<const u8*>("POSITION"), 9)
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kColName, reinterpret_cast<const u8*>("COLOR"), 6)
                    .is_ok());
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];

    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt,
        DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr color_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kRow * kRt);
    const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const u64 rtv = h->cpu_start(rtvs);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    h->write_ptr(kRtvSlot, rtv);
    const float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
    ASSERT_TRUE(h->memory
                    .write_bytes(kClear, reinterpret_cast<const u8*>(clear_rgba),
                                 sizeof(clear_rgba))
                    .is_ok());
    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    const auto put_f = [&](GuestAddr at, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        h->w32(at, bits);
    };
    put_f(kView + vp.TopLeftX, 0.f);
    put_f(kView + vp.TopLeftY, 0.f);
    put_f(kView + vp.Width, static_cast<float>(kRt));
    put_f(kView + vp.Height, static_cast<float>(kRt));
    put_f(kView + vp.MinDepth, 0.f);
    put_f(kView + vp.MaxDepth, 1.f);
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.left, 0);
    h->w32(kScissor + rect.top, 0);
    h->w32(kScissor + rect.right, kRt);
    h->w32(kScissor + rect.bottom, kRt);
    const float positions[3][2] = {{-1.f, -1.f}, {-1.f, 3.f}, {3.f, -1.f}};
    const GuestAddr position_buf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(position_buf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2), reinterpret_cast<const u8*>(positions),
                                 sizeof(positions))
                    .is_ok());
    (void)h->com(position_buf, ResourceSlot::Unmap, {{0}, {0}});

    u32 color_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    for (const Case& c : cases) {
        SCOPED_TRACE(c.format);
        h->zero(kElements, static_cast<usize>(il.size) * 2u);
        h->write_ptr(kElements + il.SemanticName, kPosName);
        h->w32(kElements + il.Format, DXGI_FORMAT_R32G32_FLOAT);
        h->write_ptr(kElements + il.size + il.SemanticName, kColName);
        h->w32(kElements + il.size + il.Format, c.format);
        h->w32(kElements + il.size + il.InputSlot, 1);
        h->zero(kDesc, gl.size);
        h->write_ptr(kDesc + gl.pRootSignature, root);
        h->write_ptr(kDesc + gl.VS_pShaderBytecode, kVs);
        h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(g_sh_vs_color));
        h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
        h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(g_sh_ps_color));
        const GuestAddr rt0 = kDesc + gl.BlendState_RenderTarget;
        h->w32(rt0 + blend.SrcBlend, D3D12_BLEND_ONE);
        h->w32(rt0 + blend.DestBlend, D3D12_BLEND_ZERO);
        h->w32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
        h->w32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
        h->w32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
        h->w32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
        h->w32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
        h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
        h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
        h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
        h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
        h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
        h->w32(kDesc + gl.InputLayout_NumElements, 2);
        h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        h->w32(kDesc + gl.NumRenderTargets, 1);
        h->w32(kDesc + gl.RTVFormats, DXGI_FORMAT_R8G8B8A8_UNORM);
        h->w32(kDesc + gl.SampleDesc_Count, 1);
        const GuestAddr pso =
            h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                           {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
        u8 colors[12] = {};
        for (u32 v = 0; v < 3; ++v) std::memcpy(colors + v * c.stride, c.bytes, c.stride);
        const GuestAddr color_buf = h->buffer(
            dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
        ASSERT_EQ(h->com(color_buf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2), colors, sizeof(colors)).is_ok());
        (void)h->com(color_buf, ResourceSlot::Unmap, {{0}, {0}});
        h->w64(kVbs + vb.BufferLocation, h->gpu_va(position_buf));
        h->w32(kVbs + vb.SizeInBytes, sizeof(positions));
        h->w32(kVbs + vb.StrideInBytes, 8);
        h->w64(kVbs + vb.size + vb.BufferLocation, h->gpu_va(color_buf));
        h->w32(kVbs + vb.size + vb.SizeInBytes, 3 * c.stride);
        h->w32(kVbs + vb.size + vb.StrideInBytes, c.stride);
        const GuestAddr list = h->list(dev, pso);
        if (color_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            h->transition(list, color, color_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {2}, {kVbs}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtvSlot}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{3}, {1}, {0}, {0}});
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM, kRt, kRt);
        h->run(dev, queue, list);
        color_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const std::vector<u8> pixels = h->read_back(color_out, kRow * kRt);
        u32 got = 0;
        std::memcpy(&got, pixels.data() + kRow + 4u, 4);
        EXPECT_EQ(got, c.pixel) << std::hex << got;
    }
}

// A stream bound with StrideInBytes 0: every vertex and every instance reads
// the element at the view's start, whatever the element's classification, step
// rate or StartInstanceLocation (measured, d3d11_instance_id_probe); an
// unbound slot reads zeros. One pipeline draws with it and with a stride.
TEST_P(D3D12MetalTest, AStrideOfZeroReadsOneElementForEveryVertexAndInstance) {
    constexpr u32 kColors[3] = {0xFF332211u, 0xFF665544u, 0xFF998877u};
    struct Draw {
        u32 streams;
        u32 stride;
        u32 start_instance;
        u32 pixel;
    };
    struct Case {
        const char* name;
        bool per_instance;
        u32 step_rate;
        std::vector<Draw> draws;
    };
    const Case cases[] = {
        {"per vertex", false, 0,
         {{2, 0, 0, kColors[0]}, {1, 0, 0, 0}, {2, 0, 2, kColors[0]}}},
        {"per instance", true, 1,
         {{2, 4, 1, kColors[1]}, {2, 0, 1, kColors[0]}, {2, 4, 2, kColors[2]}, {1, 0, 1, 0}}},
    };
    constexpr u32 kRt = 4;
    constexpr u32 kRow = 256;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    constexpr GuestAddr kVs = kShader;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kPosName = kData + 0x1A000;
    constexpr GuestAddr kColName = kData + 0x1A020;
    constexpr GuestAddr kElements = kData + 0x1A100;
    constexpr GuestAddr kView = kData + 0x1A500;
    constexpr GuestAddr kScissor = kData + 0x1A540;
    constexpr GuestAddr kVbs = kData + 0x1A580;
    constexpr GuestAddr kRtvSlot = kData + 0x1A5C0;
    constexpr GuestAddr kClear = kData + 0x1A5E0;
    ASSERT_TRUE(h->memory.write_bytes(kVs, g_sh_vs_color, sizeof(g_sh_vs_color)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPs, g_sh_ps_color, sizeof(g_sh_ps_color)).is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPosName, reinterpret_cast<const u8*>("POSITION"), 9)
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kColName, reinterpret_cast<const u8*>("COLOR"), 6)
                    .is_ok());
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];

    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt,
        DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr color_out = h->buffer(
        dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kRow * kRt);
    const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const u64 rtv = h->cpu_start(rtvs);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    h->write_ptr(kRtvSlot, rtv);
    const float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
    ASSERT_TRUE(h->memory
                    .write_bytes(kClear, reinterpret_cast<const u8*>(clear_rgba),
                                 sizeof(clear_rgba))
                    .is_ok());
    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    const auto put_f = [&](GuestAddr at, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        h->w32(at, bits);
    };
    put_f(kView + vp.TopLeftX, 0.f);
    put_f(kView + vp.TopLeftY, 0.f);
    put_f(kView + vp.Width, static_cast<float>(kRt));
    put_f(kView + vp.Height, static_cast<float>(kRt));
    put_f(kView + vp.MinDepth, 0.f);
    put_f(kView + vp.MaxDepth, 1.f);
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.left, 0);
    h->w32(kScissor + rect.top, 0);
    h->w32(kScissor + rect.right, kRt);
    h->w32(kScissor + rect.bottom, kRt);
    const float positions[3][2] = {{-1.f, -1.f}, {-1.f, 3.f}, {3.f, -1.f}};
    const GuestAddr position_buf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(position_buf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2), reinterpret_cast<const u8*>(positions),
                                 sizeof(positions))
                    .is_ok());
    (void)h->com(position_buf, ResourceSlot::Unmap, {{0}, {0}});

    u32 color_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        h->zero(kElements, static_cast<usize>(il.size) * 2u);
        h->write_ptr(kElements + il.SemanticName, kPosName);
        h->w32(kElements + il.Format, DXGI_FORMAT_R32G32_FLOAT);
        h->write_ptr(kElements + il.size + il.SemanticName, kColName);
        h->w32(kElements + il.size + il.Format, DXGI_FORMAT_R8G8B8A8_UNORM);
        if (c.per_instance) {
            h->w32(kElements + il.size + il.InputSlotClass,
                   D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA);
            h->w32(kElements + il.size + il.InstanceDataStepRate, c.step_rate);
        }
        h->w32(kElements + il.size + il.InputSlot, 1);
        h->zero(kDesc, gl.size);
        h->write_ptr(kDesc + gl.pRootSignature, root);
        h->write_ptr(kDesc + gl.VS_pShaderBytecode, kVs);
        h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(g_sh_vs_color));
        h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
        h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(g_sh_ps_color));
        const GuestAddr rt0 = kDesc + gl.BlendState_RenderTarget;
        h->w32(rt0 + blend.SrcBlend, D3D12_BLEND_ONE);
        h->w32(rt0 + blend.DestBlend, D3D12_BLEND_ZERO);
        h->w32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
        h->w32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
        h->w32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
        h->w32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
        h->w32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
        h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
        h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
        h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
        h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
        h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
        h->w32(kDesc + gl.InputLayout_NumElements, 2);
        h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        h->w32(kDesc + gl.NumRenderTargets, 1);
        h->w32(kDesc + gl.RTVFormats, DXGI_FORMAT_R8G8B8A8_UNORM);
        h->w32(kDesc + gl.SampleDesc_Count, 1);
        const GuestAddr pso =
            h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                           {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
        const GuestAddr color_buf = h->buffer(
            dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
        ASSERT_EQ(h->com(color_buf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        ASSERT_TRUE(h->memory
                        .write_bytes(h->read_ptr(kOut2),
                                     reinterpret_cast<const u8*>(kColors), sizeof(kColors))
                        .is_ok());
        (void)h->com(color_buf, ResourceSlot::Unmap, {{0}, {0}});
        h->w64(kVbs + vb.BufferLocation, h->gpu_va(position_buf));
        h->w32(kVbs + vb.SizeInBytes, sizeof(positions));
        h->w32(kVbs + vb.StrideInBytes, 8);
        h->w64(kVbs + vb.size + vb.BufferLocation, h->gpu_va(color_buf));
        h->w32(kVbs + vb.size + vb.SizeInBytes, sizeof(kColors));
        for (const Draw& d : c.draws) {
        SCOPED_TRACE(d.stride);
        h->w32(kVbs + vb.size + vb.StrideInBytes, d.stride);
        const GuestAddr list = h->list(dev, pso);
        if (color_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            h->transition(list, color, color_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {d.streams}, {kVbs}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtvSlot}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::DrawInstanced,
                     {{3}, {1}, {0}, {d.start_instance}});
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM, kRt, kRt);
        h->run(dev, queue, list);
        color_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const std::vector<u8> pixels = h->read_back(color_out, kRow * kRt);
        u32 got = 0;
        std::memcpy(&got, pixels.data() + kRow + 4u, 4);
        EXPECT_EQ(got, d.pixel) << std::hex << got;
        }
    }
}

static const unsigned char g_sh_cs_float_xchg[752] = {
    0x44, 0x58, 0x42, 0x43, 0x12, 0xb4, 0x43, 0x50, 0xb7, 0xe9, 0x70, 0x0b,
    0x46, 0xf8, 0x3e, 0xef, 0x6b, 0x6e, 0x39, 0x09, 0x01, 0x00, 0x00, 0x00,
    0xf0, 0x02, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x34, 0x00, 0x00, 0x00,
    0x08, 0x01, 0x00, 0x00, 0x18, 0x01, 0x00, 0x00, 0x28, 0x01, 0x00, 0x00,
    0x54, 0x02, 0x00, 0x00, 0x52, 0x44, 0x45, 0x46, 0xcc, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x3c, 0x00, 0x00, 0x00, 0x00, 0x05, 0x53, 0x43, 0x00, 0x01, 0x00, 0x00,
    0xa2, 0x00, 0x00, 0x00, 0x52, 0x44, 0x31, 0x31, 0x3c, 0x00, 0x00, 0x00,
    0x18, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00,
    0x24, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x9c, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
    0x04, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x9e, 0x00, 0x00, 0x00,
    0x04, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0xa0, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
    0x06, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x74, 0x00, 0x62, 0x00, 0x6f, 0x00, 0x4d, 0x69, 0x63, 0x72, 0x6f, 0x73,
    0x6f, 0x66, 0x74, 0x20, 0x28, 0x52, 0x29, 0x20, 0x48, 0x4c, 0x53, 0x4c,
    0x20, 0x53, 0x68, 0x61, 0x64, 0x65, 0x72, 0x20, 0x43, 0x6f, 0x6d, 0x70,
    0x69, 0x6c, 0x65, 0x72, 0x20, 0x31, 0x30, 0x2e, 0x31, 0x00, 0xab, 0xab,
    0x49, 0x53, 0x47, 0x4e, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x08, 0x00, 0x00, 0x00, 0x4f, 0x53, 0x47, 0x4e, 0x08, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x53, 0x48, 0x45, 0x58,
    0x24, 0x01, 0x00, 0x00, 0x50, 0x00, 0x05, 0x00, 0x49, 0x00, 0x00, 0x00,
    0x6a, 0x08, 0x00, 0x01, 0x9c, 0x18, 0x00, 0x04, 0x00, 0xe0, 0x11, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x55, 0x55, 0x00, 0x00, 0x9c, 0x08, 0x00, 0x04,
    0x00, 0xe0, 0x11, 0x00, 0x01, 0x00, 0x00, 0x00, 0x55, 0x55, 0x00, 0x00,
    0x9d, 0x00, 0x00, 0x03, 0x00, 0xe0, 0x11, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x68, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x00, 0x9b, 0x00, 0x00, 0x04,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xb8, 0x00, 0x00, 0x0c, 0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0xe0, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x20, 0x40,
    0xb8, 0x00, 0x00, 0x09, 0x22, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0xe0, 0x11, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x40, 0xc0,
    0xa3, 0x00, 0x00, 0x8c, 0xc2, 0x00, 0x00, 0x80, 0x43, 0x55, 0x15, 0x00,
    0x42, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x96, 0xec, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xa3, 0x00, 0x00, 0x8c, 0x42, 0x00, 0x00, 0x80, 0x43, 0x55, 0x15, 0x00,
    0x82, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x96, 0xe3, 0x11, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xa6, 0x00, 0x00, 0x07, 0xf2, 0xe0, 0x11, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x0e, 0x10, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x3e, 0x00, 0x00, 0x01, 0x53, 0x54, 0x41, 0x54,
    0x94, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
};

// Version 1.0 root tables use volatile descriptors. Copy a contiguous span
// of committed texture views after Close, then update only the middle view.
// The same closed list uses table bases A, A, B, then A with a different
// PSO and root parameter order. A rewrite changes only A on resubmission.
TEST_P(D3D12MetalTest, ClosedListReadsCopiedTextureSrvsOnEachSubmission) {
    constexpr u32 format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    constexpr u32 slot_count = 3;
    constexpr u32 changed_slot = 1;
    constexpr std::array<std::array<float, 4>, slot_count> texels{{
        {1.f, 2.f, 4.f, 8.f}, {16.f, 32.f, 64.f, 128.f}, {-1.f, -2.f, -4.f, -8.f}}};
    auto rewritten = texels;
    rewritten[changed_slot] = {128.f, 64.f, 32.f, 16.f};
    const std::array<std::array<float, 4>, slot_count> alternate{{
        texels[1], texels[2], rewritten[changed_slot]}};
    constexpr u32 row_pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr u32 texture_stride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    constexpr usize texel_bytes = sizeof(texels[0]);
    constexpr usize result_bytes = sizeof(texels);
    constexpr usize dispatch_count = 4;
    constexpr usize output_bytes = dispatch_count * result_bytes;
    static_assert(result_bytes % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 0);
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = slot_count;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.ranges = {srv};
    RootParameter output;
    output.parameter_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
    RootSignatureDesc rs;
    rs.parameters = {table, output};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    rs.parameters = {output, table};
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr swapped_root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_NE(root, 0u);
    ASSERT_NE(swapped_root, 0u);
    ASSERT_TRUE(h->memory.write_bytes(kShader, binding_cs_copied_texture_srv,
                                     sizeof(binding_cs_copied_texture_srv)).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    const auto make_pso = [&](GuestAddr signature) {
        h->zero(kDesc, cl.size);
        h->write_ptr(kDesc + cl.pRootSignature, signature);
        h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
        h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(binding_cs_copied_texture_srv));
        return h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
            {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    };
    const GuestAddr pso = make_pso(root);
    const GuestAddr swapped_pso = make_pso(swapped_root);
    ASSERT_NE(pso, 0u);
    ASSERT_NE(swapped_pso, 0u);

    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, texels.size() * texture_stride);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (usize i = 0; i < texels.size(); ++i) {
        ASSERT_TRUE(h->memory.write_bytes(mapped + i * texture_stride,
            reinterpret_cast<const u8*>(texels[i].data()), texel_bytes).is_ok());
    }
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

    const GuestAddr online = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                     2 * slot_count + 1, true);
    const GuestAddr offline = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                      slot_count + 1, false);
    const u64 stride = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                              {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    ASSERT_NE(stride, 0u);
    const u64 online_cpu = h->cpu_start(online) + stride;
    const u64 offline_cpu = h->cpu_start(offline);
    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    const auto& copy_layout = layout::D3D12_TEXTURE_COPY_LOCATION[GetParam()];
    const GuestAddr init = h->list(dev, 0);
    for (usize i = 0; i < texels.size(); ++i) {
        const GuestAddr texture = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_DIMENSION_TEXTURE2D,
            1, 1, format, 0);
        ASSERT_NE(texture, 0u);
        h->zero(kDesc, copy_layout.size);
        h->zero(kDesc2, copy_layout.size);
        h->write_ptr(kDesc + copy_layout.pResource, texture);
        h->w32(kDesc + copy_layout.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        h->write_ptr(kDesc2 + copy_layout.pResource, upload);
        h->w32(kDesc2 + copy_layout.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
        h->w64(kDesc2 + copy_layout.PlacedFootprint_Offset, i * texture_stride);
        h->w32(kDesc2 + copy_layout.PlacedFootprint_Footprint_Format, format);
        h->w32(kDesc2 + copy_layout.PlacedFootprint_Footprint_Width, 1);
        h->w32(kDesc2 + copy_layout.PlacedFootprint_Footprint_Height, 1);
        h->w32(kDesc2 + copy_layout.PlacedFootprint_Footprint_Depth, 1);
        h->w32(kDesc2 + copy_layout.PlacedFootprint_Footprint_RowPitch, row_pitch);
        (void)h->com(init, GraphicsCommandListSlot::CopyTextureRegion,
                     {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
        h->transition(init, texture, D3D12_RESOURCE_STATE_COPY_DEST,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        const u64 descriptor = offline_cpu + i * stride;
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{texture}, {0}, {descriptor}});
        if (i == changed_slot) {
            constexpr u32 shift = D3D12_SHADER_COMPONENT_MAPPING_SHIFT;
            constexpr u32 reverse = D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3 |
                (D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2 << shift) |
                (D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1 << (2 * shift)) |
                (D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0 << (3 * shift)) |
                D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;
            h->zero(kDesc, sl.size);
            h->w32(kDesc + sl.Format, format);
            h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE2D);
            h->w32(kDesc + sl.Shader4ComponentMapping, reverse);
            h->w32(kDesc + sl.Texture2D_MipLevels, 1);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                         {{texture}, {kDesc}, {offline_cpu + slot_count * stride}});
        }
    }
    h->run(dev, queue, init);

    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, output_bytes,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                        D3D12_RESOURCE_STATE_COPY_DEST, output_bytes);
    const GuestAddr list = h->list(dev, pso);
    h->write_ptr(kArray, online);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    const u64 table_gpu = h->gpu_start(online) + stride;
    const u64 out_gpu = h->gpu_va(out);
    const auto dispatch = [&](GuestAddr signature, u32 srv_index, u32 uav_index,
                              u64 source_gpu, u64 result_gpu) {
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{signature}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{srv_index}, Harness::wide(source_gpu)});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootUnorderedAccessView,
                     {{uav_index}, Harness::wide(result_gpu)});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    };
    dispatch(root, 0, 1, table_gpu, out_gpu);
    dispatch(root, 0, 1, table_gpu, out_gpu + result_bytes);
    dispatch(root, 0, 1, table_gpu + slot_count * stride, out_gpu + 2 * result_bytes);
    (void)h->com(list, GraphicsCommandListSlot::SetPipelineState, {{swapped_pso}});
    dispatch(swapped_root, 1, 0, table_gpu, out_gpu + 3 * result_bytes);
    h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                  Harness::wide(output_bytes)});
    h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);

    constexpr GuestAddr dest_start = kArray + 0x40;
    constexpr GuestAddr source_start = kArray + 0x60;
    constexpr GuestAddr range_size = kArray + 0x80;
    const auto copy_range = [&](u32 first_dest, u32 first_source, u32 count) {
        h->write_ptr(dest_start, online_cpu + first_dest * stride);
        h->write_ptr(source_start, offline_cpu + first_source * stride);
        h->w32(range_size, count);
        (void)h->com(dev, DeviceSlot::CopyDescriptors,
                     {{1}, {dest_start}, {range_size}, {1}, {source_start}, {range_size},
                      {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    };
    // Initialize table B after Close. Its slot order differs from A, and
    // it is left untouched when the list is resubmitted.
    copy_range(slot_count, 1, slot_count);
    const auto submit = [&](u32 first_dest, u32 first_source, u32 count,
                             u32 table_a_resolves, u32 table_b_resolves,
                             const auto& expected) {
        SCOPED_TRACE(first_dest);
        copy_range(first_dest, first_source, count);
        auto& frontend = h->manager->frontend();
        const bool prepared_enabled = switches::d3d12::d3d12_prepared_texture_srvs.enabled();
        const bool cached_id_enabled = prepared_enabled &&
            switches::d3d12::d3d12_cache_prepared_texture_ids.enabled();
        for (u32 slot = 0; slot < slot_count; ++slot) {
            SCOPED_TRACE(slot);
            const u32 original_slot = slot >= first_dest && slot - first_dest < count
                ? first_source + (slot - first_dest) : slot;
            const auto* original = frontend.cpu_descriptor(offline_cpu + original_slot * stride,
                                                            nullptr);
            const auto* copied = frontend.cpu_descriptor(online_cpu + slot * stride, nullptr);
            ASSERT_NE(original, nullptr);
            ASSERT_NE(copied, nullptr);
            const auto& prepared = copied->prepared_texture;
            EXPECT_EQ(prepared.texture != nullptr, prepared_enabled);
            EXPECT_EQ(prepared.gpu_resource_id != 0, cached_id_enabled);
            EXPECT_EQ(prepared.texture, original->prepared_texture.texture);
            EXPECT_EQ(prepared.gpu_resource_id, original->prepared_texture.gpu_resource_id);
        }
        namespace fp = ::vitreo::graphics::frame_profile;
        const bool profile_enabled = fp::enabled();
        fp::set_enabled_for_testing(true);
        (void)fp::take();
        h->run_closed(dev, queue, list);
        const auto profile = fp::take();
        fp::set_enabled_for_testing(profile_enabled);
        // The replay's counts; a list translated at Close counted while
        // the profile was off and resolves the copies in one sync.
        if (!frontend.close_translating()) {
            const bool closed_bindings = switches::d3d12::d3d12_closed_compute_bindings.enabled();
            EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::ClosedComputeBindingHits)],
                      closed_bindings ? dispatch_count : 0u);
            const bool reuse_params = switches::d3d12::d3d12_reuse_heap_window_params.enabled();
            EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowParamUploadHits)],
                      reuse_params ? 2u : 0u);
            EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)],
                      table_a_resolves + table_b_resolves);
            const bool batched = prepared_enabled &&
                switches::d3d12::d3d12_batch_prepared_texture_srvs.enabled() &&
                !switches::d3d12::d3d12_trace_srv_lod.enabled();
            EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowPreparedBatches)],
                      batched ? (table_a_resolves > 1u) + (table_b_resolves > 1u) : 0u);
        }
        const auto result = h->read_back(readback, output_bytes);
        std::array<std::array<std::array<float, 4>, slot_count>, dispatch_count> words{};
        std::memcpy(words.data(), result.data(), output_bytes);
        EXPECT_EQ(words[0], expected);
        EXPECT_EQ(words[1], expected);
        EXPECT_EQ(words[2], alternate);
        EXPECT_EQ(words[3], expected);
    };
    submit(0, 0, slot_count, slot_count, slot_count, texels);
    const bool skip_repeats = switches::d3d12::d3d12_prepared_texture_srvs.enabled() &&
        switches::d3d12::d3d12_skip_repeated_prepared_srvs.enabled() &&
        !switches::d3d12::d3d12_trace_srv_lod.enabled();
    submit(0, 0, slot_count, skip_repeats ? 0u : slot_count, 0, texels);
    submit(changed_slot, slot_count, 1, 1, 0, rewritten);
}

/// Four 1x1 R32G32B32A32_FLOAT textures behind views in a CPU-only heap
/// (texture k's texel is value(k)), a shader-visible heap of two three-slot
/// tables, and binding_cs_copied_texture_srv (cs_5_1: t0..t2 are a heap
/// window) storing a table's three texels into a raw UAV given as a root
/// UAV. For lists translated at Close (VITREO_D3D12_CLOSE_TRANSLATE).
class WindowCopyRig {
public:
    static constexpr u32 kTextures = 4;
    static constexpr u32 kSlots = 3;
    static constexpr u64 kResultBytes = kSlots * 16u;
    using Texel = std::array<float, 4>;

    WindowCopyRig(Harness& harness, bool x64) : h(harness), p(x64) {}

    [[nodiscard]] static Texel value(u32 k) {
        const float base = static_cast<float>(k + 1u);
        return {base, base * 10.0f, base * 100.0f, base * 1000.0f};
    }

    void build() {
        dev = h.device();
        queue = h.queue(dev);
        RootDescriptorRange srv;
        srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv.num_descriptors = kSlots;
        RootParameter table;
        table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.ranges = {srv};
        RootParameter output;
        output.parameter_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
        RootSignatureDesc rs;
        rs.parameters = {table, output};
        std::vector<u8> blob;
        std::string error;
        ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
            << error;
        ASSERT_TRUE(h.memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
        root = h.made(h.com(dev, DeviceSlot::CreateRootSignature,
                            {{0}, {kBlob}, {blob.size()}, {h.iid(IID_ID3D12ROOTSIGNATURE)},
                             {kOut}}));
        ASSERT_TRUE(h.memory.write_bytes(kShader, binding_cs_copied_texture_srv,
                                         sizeof(binding_cs_copied_texture_srv)).is_ok());
        const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[p];
        h.zero(kDesc, cl.size);
        h.write_ptr(kDesc + cl.pRootSignature, root);
        h.write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
        h.write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(binding_cs_copied_texture_srv));
        pso = h.made(h.com(dev, DeviceSlot::CreateComputePipelineState,
                           {{kDesc}, {h.iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
        ASSERT_NE(root, 0u);
        ASSERT_NE(pso, 0u);
        stride = h.com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                       {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
        online = h.heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * kSlots, true);
        offline = h.heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTextures, false);
        build_textures();
        out = h.buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       2 * kResultBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        readback = h.buffer(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                            2 * kResultBytes);
    }

    /// Copy texture views @p views into table @p table's slots.
    void point(u32 table, const std::array<u32, kSlots>& views) {
        for (u32 slot = 0; slot < kSlots; ++slot) {
            h.write_ptr(kArray + 0x40, h.cpu_start(online) + (table * kSlots + slot) * stride);
            h.write_ptr(kArray + 0x60, h.cpu_start(offline) + views[slot] * stride);
            h.w32(kArray + 0x80, 1);
            (void)h.com(dev, DeviceSlot::CopyDescriptors,
                        {{1}, {kArray + 0x40}, {kArray + 0x80}, {1}, {kArray + 0x60},
                         {kArray + 0x80}, {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
        }
    }

    /// Record into @p list a dispatch reading table @p table into result
    /// @p result of the UAV, then a copy of both results to the readback.
    void record(GuestAddr list, u32 table, u32 result) {
        h.write_ptr(kArray, online);
        (void)h.com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h.com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        (void)h.com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                    {{0}, Harness::wide(h.gpu_start(online) + table * kSlots * stride)});
        (void)h.com(list, GraphicsCommandListSlot::SetComputeRootUnorderedAccessView,
                    {{1}, Harness::wide(h.gpu_va(out) + result * kResultBytes)});
        (void)h.com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h.transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h.com(list, GraphicsCommandListSlot::CopyBufferRegion,
                    {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                     Harness::wide(2 * kResultBytes)});
        h.transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    [[nodiscard]] std::array<Texel, kSlots> result(u32 index) {
        const auto bytes = h.read_back(readback, 2 * kResultBytes);
        std::array<Texel, kSlots> texels{};
        std::memcpy(texels.data(), bytes.data() + index * kResultBytes, kResultBytes);
        return texels;
    }

    [[nodiscard]] static std::array<Texel, kSlots> expected(const std::array<u32, kSlots>& views) {
        return {value(views[0]), value(views[1]), value(views[2])};
    }

    Harness& h;
    const bool p;
    GuestAddr dev{0};
    GuestAddr queue{0};
    GuestAddr root{0};
    GuestAddr pso{0};
    GuestAddr online{0};
    GuestAddr offline{0};
    GuestAddr out{0};
    GuestAddr readback{0};
    u64 stride{0};

private:
    void build_textures() {
        constexpr u32 kFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
        constexpr u64 kStride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
        const GuestAddr upload = h.buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                          D3D12_RESOURCE_STATE_GENERIC_READ, kTextures * kStride);
        ASSERT_EQ(h.com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        const GuestAddr mapped = h.read_ptr(kOut2);
        for (u32 k = 0; k < kTextures; ++k) {
            const Texel texel = value(k);
            ASSERT_TRUE(h.memory.write_bytes(mapped + k * kStride,
                                             reinterpret_cast<const u8*>(texel.data()),
                                             sizeof(texel)).is_ok());
        }
        (void)h.com(upload, ResourceSlot::Unmap, {{0}, {0}});
        const auto& copy = layout::D3D12_TEXTURE_COPY_LOCATION[p];
        const GuestAddr init = h.list(dev, 0);
        for (u32 k = 0; k < kTextures; ++k) {
            const GuestAddr texture = h.resource(dev, D3D12_HEAP_TYPE_DEFAULT,
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1,
                kFormat, 0);
            ASSERT_NE(texture, 0u);
            h.zero(kDesc, copy.size);
            h.zero(kDesc2, copy.size);
            h.write_ptr(kDesc + copy.pResource, texture);
            h.w32(kDesc + copy.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
            h.write_ptr(kDesc2 + copy.pResource, upload);
            h.w32(kDesc2 + copy.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
            h.w64(kDesc2 + copy.PlacedFootprint_Offset, k * kStride);
            h.w32(kDesc2 + copy.PlacedFootprint_Footprint_Format, kFormat);
            h.w32(kDesc2 + copy.PlacedFootprint_Footprint_Width, 1);
            h.w32(kDesc2 + copy.PlacedFootprint_Footprint_Height, 1);
            h.w32(kDesc2 + copy.PlacedFootprint_Footprint_Depth, 1);
            h.w32(kDesc2 + copy.PlacedFootprint_Footprint_RowPitch,
                  D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
            (void)h.com(init, GraphicsCommandListSlot::CopyTextureRegion,
                        {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
            h.transition(init, texture, D3D12_RESOURCE_STATE_COPY_DEST,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            (void)h.com(dev, DeviceSlot::CreateShaderResourceView,
                        {{texture}, {0}, {h.cpu_start(offline) + k * stride}});
        }
        h.run(dev, queue, init);
    }
};

/// The translation counters of @p frontend at one point.
struct CloseCounts {
    explicit CloseCounts(Frontend& frontend)
        : translated(frontend.m_close_translated.load()),
          fallbacks(frontend.m_close_fallbacks.load()),
          stale(frontend.m_close_stale.load()) {}
    u64 translated;
    u64 fallbacks;
    u64 stale;
};

// Learn (ID3D12CommandQueue::ExecuteCommandLists): a closed list may be
// executed any number of times and on any queue of its type. Root signature
// 1.0 tables are DESCRIPTORS_VOLATILE: each execution reads the descriptors
// the heap holds when it is executed, including writes after Close.
TEST_P(D3D12MetalTest, CloseTranslatedListReadsEachExecutionsDescriptorsOnAnyQueue) {
    WindowCopyRig r(*h, GetParam());
    r.build();
    if (HasFatalFailure()) return;
    Frontend& frontend = h->manager->frontend();
    const CloseCounts before(frontend);
    const GuestAddr list = h->list(r.dev, r.pso);
    r.record(list, 0, 0);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
    frontend.drain_close_translations();
    const bool translating = frontend.close_translating();
    EXPECT_EQ(frontend.m_close_translated.load() - before.translated, translating ? 1u : 0u);
    const GuestAddr other_queue = h->queue(r.dev);
    struct Run {
        GuestAddr queue;
        std::array<u32, WindowCopyRig::kSlots> views;
    };
    for (const Run& run : {Run{r.queue, {0, 1, 2}}, Run{r.queue, {3, 2, 1}},
                           Run{other_queue, {1, 3, 0}}, Run{r.queue, {2, 0, 3}}}) {
        SCOPED_TRACE(run.views[0]);
        r.point(0, run.views);
        h->run_closed(r.dev, run.queue, list);
        EXPECT_EQ(r.result(0), WindowCopyRig::expected(run.views));
    }
    EXPECT_EQ(frontend.m_close_fallbacks.load(), before.fallbacks);
    EXPECT_EQ(frontend.m_close_stale.load(), before.stale);
}

// Learn (Root Signature Version 1.0 / DESCRIPTORS_VOLATILE): the descriptors a
// table names may be written until the list is executed, and it reads what they
// hold then. A shader without heap windows (cs_5_0) binds its records at
// Close: a list one of whose slots was written with another view since runs the
// new view, and one whose slots say the same keeps its translation.
TEST_P(D3D12MetalTest, CloseTranslatedPerSlotTableReadsTheViewsItIsExecutedWith) {
    constexpr u32 kDwords = 64;
    constexpr u32 kBytes = kDwords * 4u;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = 1;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.ranges = {srv};
    RootParameter output;
    output.parameter_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
    RootSignatureDesc rs;
    rs.parameters = {table, output};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                                          {{0}, {kBlob}, {blob.size()},
                                           {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    const std::vector<u8> shader = raw_copy_shader(false);
    ASSERT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);

    // Buffer k holds (k + 1) << 16 | dword.
    constexpr u32 kBuffers = 3;
    std::array<GuestAddr, kBuffers> data{};
    for (u32 k = 0; k < kBuffers; ++k) {
        data[k] = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, kBytes);
        ASSERT_EQ(h->com(data[k], ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        const GuestAddr mapped = h->read_ptr(kOut2);
        for (u32 i = 0; i < kDwords; ++i) h->w32(mapped + i * 4u, ((k + 1u) << 16u) | i);
    }
    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, true);
    const u32 stride = static_cast<u32>(h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                               {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    // The first @p dwords dwords of buffer @p k, as slot @p slot.
    const auto view = [&](u32 slot, u32 k, u32 dwords) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_TYPELESS);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w32(kDesc + sl.Buffer_NumElements, dwords);
        h->w32(kDesc + sl.Buffer_Flags, D3D12_BUFFER_SRV_FLAG_RAW);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{data[k]}, {kDesc}, {h->cpu_start(heap) + slot * stride}});
    };
    const GuestAddr out =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kBytes,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback =
        h->buffer(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kBytes);
    Frontend& frontend = h->manager->frontend();
    const auto closed_list = [&](u32 slot) {
        const GuestAddr list = h->list(dev, pso);
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(heap) + slot * stride)});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootUnorderedAccessView,
                     {{1}, Harness::wide(h->gpu_va(out))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                      Harness::wide(kBytes)});
        h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        EXPECT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        frontend.drain_close_translations();
        return list;
    };
    const auto expect = [&](GuestAddr list, u32 k, u32 dwords) {
        h->run_closed(dev, queue, list);
        const std::vector<u8> bytes = h->read_back(readback, kBytes);
        for (u32 i = 0; i < kDwords; ++i) {
            u32 got = 0;
            std::memcpy(&got, bytes.data() + i * 4u, 4);
            // D3D11.3 functional spec, ld_raw: out of bounds reads return 0.
            ASSERT_EQ(got, i < dwords ? ((k + 1u) << 16u) | i : 0u) << "dword " << i;
        }
    };
    const u64 translating = frontend.close_translating() ? 1u : 0u;
    const CloseCounts before(frontend);
    const auto stale = [&] { return frontend.m_close_stale.load() - before.stale; };

    view(0, 0, kDwords);
    const GuestAddr list = closed_list(0);
    EXPECT_EQ(frontend.m_close_translated.load() - before.translated, translating);
    EXPECT_EQ(frontend.m_close_fallbacks.load(), before.fallbacks);
    {
        SCOPED_TRACE("as closed, twice");
        expect(list, 0, kDwords);
        expect(list, 0, kDwords);
        EXPECT_EQ(stale(), 0u);
    }
    {
        SCOPED_TRACE("the same view written again, and a slot beside the table");
        const GuestAddr same = closed_list(0);
        view(0, 0, kDwords);
        view(1, 2, kDwords);
        expect(same, 0, kDwords);
        EXPECT_EQ(stale(), 0u);
    }
    {
        SCOPED_TRACE("another resource");
        const GuestAddr other = closed_list(0);
        view(0, 1, kDwords);
        expect(other, 1, kDwords);
        EXPECT_EQ(stale(), translating);
        // Its translation holds the view it was closed with: replayed again.
        expect(other, 1, kDwords);
    }
    {
        SCOPED_TRACE("another range of the same resource");
        const GuestAddr shorter = closed_list(0);
        view(0, 1, 16);
        expect(shorter, 1, 16);
        EXPECT_GE(stale(), 2u * translating);
    }
    {
        SCOPED_TRACE("copied over (CopyDescriptorsSimple)");
        view(2, 0, kDwords);
        const GuestAddr copied = closed_list(2);
        (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                     {{1}, {h->cpu_start(heap) + 2u * stride}, {h->cpu_start(heap) + stride},
                      {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
        expect(copied, 2, kDwords);
    }
}

// Learn (ID3D12GraphicsCommandList::ResolveQueryData): the values land in the
// destination in order with the commands around it, and a fence signaled after
// the list says they are there. A READBACK destination is read by the CPU only.
TEST_P(D3D12MetalTest, TimestampsResolvedForReadbackAreThereWhenTheFenceIsReached) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr second = h->queue(dev);
    Frontend& frontend = h->manager->frontend();
    constexpr u32 kQueries = 4;
    constexpr u32 kBytes = 256;
    // D3D12_QUERY_HEAP_DESC {Type, Count, NodeMask}.
    h->zero(kDesc, 12);
    h->w32(kDesc, D3D12_QUERY_HEAP_TYPE_TIMESTAMP);
    h->w32(kDesc + 4, kQueries);
    const GuestAddr heap = h->made(h->com(dev, DeviceSlot::CreateQueryHeap,
                                          {{kDesc}, {h->iid(IID_ID3D12QUERYHEAP)}, {kOut}}));
    ASSERT_NE(heap, 0u);
    const auto readback = [&] {
        return h->buffer(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kBytes);
    };
    const GuestAddr upload =
        h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, kBytes);
    constexpr u32 kPattern = 0xC0DEC0DEu;
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 i = 0; i < kBytes; i += 4) h->w32(mapped + i, kPattern);
    // Work to time: a copy.
    const GuestAddr scratch =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, kBytes);
    const auto copy = [&](GuestAddr list, GuestAddr dst) {
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{dst}, Harness::wide(0), {upload}, Harness::wide(0), Harness::wide(kBytes)});
    };
    const auto end = [&](GuestAddr list, u32 index) {
        copy(list, scratch);
        (void)h->com(list, GraphicsCommandListSlot::EndQuery,
                     {{heap}, {D3D12_QUERY_TYPE_TIMESTAMP}, {index}});
    };
    const auto resolve = [&](GuestAddr list, u32 first, u32 count, GuestAddr dst) {
        (void)h->com(list, GraphicsCommandListSlot::ResolveQueryData,
                     {{heap}, {D3D12_QUERY_TYPE_TIMESTAMP}, {first}, {count}, {dst},
                      Harness::wide(0)});
    };
    const auto close = [&](GuestAddr list) {
        EXPECT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        frontend.drain_close_translations();
    };
    const auto values = [&](GuestAddr buffer) {
        const std::vector<u8> bytes = h->read_back(buffer, kBytes);
        std::array<u64, kBytes / 8> out{};
        std::memcpy(out.data(), bytes.data(), kBytes);
        return out;
    };
    const u64 patterns = u64{kPattern} << 32 | kPattern;
    const CloseCounts before(frontend);
    const u64 translating = frontend.close_translating() ? 1u : 0u;

    u64 last = 0;
    {
        SCOPED_TRACE("one list, run twice");
        const GuestAddr out = readback();
        const GuestAddr list = h->list(dev, 0);
        end(list, 0);
        end(list, 1);
        resolve(list, 0, 3, out);
        close(list);
        EXPECT_EQ(frontend.m_close_translated.load() - before.translated, translating);
        EXPECT_EQ(frontend.m_close_fallbacks.load(), before.fallbacks);
        for (int run = 0; run < 2; ++run) {
            h->run_closed(dev, queue, list);
            const auto got = values(out);
            EXPECT_GT(got[0], last);
            EXPECT_GE(got[1], got[0]);
            EXPECT_EQ(got[2], 0u);  // never ended
            last = got[1];
        }
    }
    {
        SCOPED_TRACE("two closed lists end the same query");
        const std::array<GuestAddr, 2> out{readback(), readback()};
        std::array<GuestAddr, 2> lists{};
        for (u32 k = 0; k < 2; ++k) {
            lists[k] = h->list(dev, 0);
            end(lists[k], 0);
            resolve(lists[k], 0, 1, out[k]);
            close(lists[k]);
        }
        for (const GuestAddr list : lists) h->run_closed(dev, queue, list);
        const u64 first = values(out[0])[0];
        EXPECT_GT(first, last);
        EXPECT_GT(values(out[1])[0], first);
    }
    {
        SCOPED_TRACE("a copy after the resolve, in its list and in the next");
        const std::array<GuestAddr, 2> out{readback(), readback()};
        const GuestAddr one = h->list(dev, 0);
        end(one, 0);
        resolve(one, 0, 1, out[0]);
        copy(one, out[0]);
        resolve(one, 0, 1, out[1]);
        close(one);
        const GuestAddr two = h->list(dev, 0);
        copy(two, out[1]);
        close(two);
        h->write_ptr(kArray, one);
        (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
        h->run_closed(dev, queue, two);
        EXPECT_EQ(values(out[0])[0], patterns);
        EXPECT_EQ(values(out[1])[0], patterns);
    }
    {
        SCOPED_TRACE("a resolve after the copy");
        const GuestAddr out = readback();
        const GuestAddr list = h->list(dev, 0);
        copy(list, out);
        end(list, 0);
        resolve(list, 0, 1, out);
        close(list);
        h->run_closed(dev, queue, list);
        const auto got = values(out);
        EXPECT_GT(got[0], last);
        EXPECT_NE(got[0], patterns);
        EXPECT_EQ(got[1], patterns);
    }
    {
        SCOPED_TRACE("another queue waits for the signal behind the resolve");
        const GuestAddr fence = h->made(h->com(
            dev, DeviceSlot::CreateFence,
            {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
        const GuestAddr out = readback();
        for (u64 frame = 1; frame <= 20; ++frame) {
            ASSERT_EQ(h->com(out, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
            const GuestAddr host = h->read_ptr(kOut2);
            h->w32(host, 0);
            h->w32(host + 4, 0);
            const GuestAddr list = h->list(dev, 0);
            end(list, 0);
            resolve(list, 0, 1, out);
            close(list);
            h->write_ptr(kArray, list);
            (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
            ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal,
                             {{fence}, Harness::wide(2 * frame - 1)}), S_OK);
            ASSERT_EQ(h->com(second, CommandQueueSlot::Wait,
                             {{fence}, Harness::wide(2 * frame - 1)}), S_OK);
            ASSERT_EQ(h->com(second, CommandQueueSlot::Signal,
                             {{fence}, Harness::wide(2 * frame)}), S_OK);
            ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion,
                             {Harness::wide(2 * frame), {0}}), S_OK);
            const u64 got = values(out)[0];
            EXPECT_GT(got, last) << "frame " << frame;
            last = got;
        }
    }
}

// Learn (ID3D12CommandQueue::Wait): the queue's later work runs once the fence
// has the value, so it sees what the queue that signals it wrote before.
TEST_P(D3D12MetalTest, WorkBehindAQueueWaitSeesWhatWasBeforeTheSignal) {
    const GuestAddr dev = h->device();
    const std::array<GuestAddr, 2> queues{h->queue(dev), h->queue(dev)};
    constexpr u32 kBytes = 4u << 20;
    constexpr u32 kStride = 4096;
    const GuestAddr upload =
        h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, kBytes);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    const std::array<GuestAddr, 2> local{
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, kBytes),
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, kBytes)};
    const GuestAddr readback =
        h->buffer(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kBytes);
    const GuestAddr fence = h->made(h->com(
        dev, DeviceSlot::CreateFence,
        {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
    ASSERT_NE(fence, 0u);
    u64 value = 0;
    const auto copy = [&](GuestAddr queue, GuestAddr dst, GuestAddr src) {
        const GuestAddr list = h->list(dev, 0);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{dst}, Harness::wide(0), {src}, Harness::wide(0), Harness::wide(kBytes)});
        ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        h->write_ptr(kArray, list);
        (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
    };
    const auto signal = [&](GuestAddr queue) {
        ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, Harness::wide(++value)}),
                  S_OK);
    };
    const auto wait = [&](GuestAddr queue, u64 at) {
        ASSERT_EQ(h->com(queue, CommandQueueSlot::Wait, {{fence}, Harness::wide(at)}), S_OK);
    };
    // upload -> local 0 on one queue, -> local 1 on the other, -> readback on
    // the first again, each behind the signal of the one before.
    const auto round = [&](u32 seed) {
        for (u32 i = 0; i < kBytes; i += kStride) h->w32(mapped + i, seed + i);
        copy(queues[0], local[0], upload);
        signal(queues[0]);
        wait(queues[1], value);
        copy(queues[1], local[1], local[0]);
        signal(queues[1]);
        wait(queues[0], value - 1);  // an older value of the same fence too
        wait(queues[0], value);
        copy(queues[0], readback, local[1]);
        signal(queues[0]);
        ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion,
                         {Harness::wide(value), {0}}), S_OK);
        const std::vector<u8> bytes = h->read_back(readback, kBytes);
        u32 wrong = 0;
        for (u32 i = 0; i < kBytes; i += kStride) {
            u32 got = 0;
            std::memcpy(&got, bytes.data() + i, 4);
            wrong += got != seed + i;
        }
        ASSERT_EQ(wrong, 0u) << "seed " << seed;
    };
    for (u32 k = 0; k < 12; ++k) {
        round(0x1000'0000u * (k + 1));
        if (HasFatalFailure()) return;
    }
    {
        // Lowered by the CPU: a wait for a value of before is held until the
        // fence reaches it again.
        SCOPED_TRACE("lowered fence");
        ASSERT_EQ(h->com(fence, FenceSlot::Signal, {Harness::wide(1)}), S_OK);
        const u64 again = value;
        value = 1;
        const GuestAddr done = h->made(h->com(
            dev, DeviceSlot::CreateFence,
            {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
        wait(queues[1], again);
        ASSERT_EQ(h->com(queues[1], CommandQueueSlot::Signal, {{done}, Harness::wide(1)}), S_OK);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        EXPECT_EQ(h->com(done, FenceSlot::GetCompletedValue, {}, true), 0u);
        ASSERT_EQ(h->com(fence, FenceSlot::Signal, {Harness::wide(again)}), S_OK);
        ASSERT_EQ(h->com(done, FenceSlot::SetEventOnCompletion, {Harness::wide(1), {0}}), S_OK);
        value = again;
        round(0x7000'0000u);
    }
}

// Learn (ID3D12GraphicsCommandList::ExecuteIndirect): the GPU reads the
// arguments, and the count from the count buffer, when it runs the list, so a
// list translated at Close runs what the buffers hold at each execution.
TEST_P(D3D12MetalTest, CloseTranslatedIndirectDispatchReadsItsArgumentsWhenItRuns) {
    WindowCopyRig r(*h, GetParam());
    r.build();
    if (HasFatalFailure()) return;
    Frontend& frontend = h->manager->frontend();
    const CloseCounts before(frontend);
    const std::array<u32, WindowCopyRig::kSlots> views{2, 0, 3};
    r.point(0, views);
    // D3D12_INDIRECT_ARGUMENT_DESC {Type}, D3D12_COMMAND_SIGNATURE_DESC.
    h->zero(kDesc2, 32);
    h->w32(kDesc2, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH);
    const auto& sl = layout::D3D12_COMMAND_SIGNATURE_DESC[GetParam()];
    h->zero(kDesc, sl.size);
    h->w32(kDesc + sl.ByteStride, 12);
    h->w32(kDesc + sl.NumArgumentDescs, 1);
    h->write_ptr(kDesc + sl.pArgumentDescs, kDesc2);
    const GuestAddr signature =
        h->made(h->com(r.dev, DeviceSlot::CreateCommandSignature,
                       {{kDesc}, {0}, {h->iid(IID_ID3D12COMMANDSIGNATURE)}, {kOut}}));
    ASSERT_NE(signature, 0u);
    // {x, y, z} at 0, the count at 256.
    const GuestAddr args = h->buffer(r.dev, D3D12_HEAP_TYPE_UPLOAD,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, 512);
    ASSERT_EQ(h->com(args, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 word = 0; word < 3; ++word) h->w32(mapped + word * 4u, 0);
    h->w32(mapped + 256, 0);
    frontend.drain_close_translations();
    const bool translating = frontend.close_translating();
    for (const bool counted : {false, true}) {
        SCOPED_TRACE(counted);
        const u32 result = counted ? 1u : 0u;
        const GuestAddr list = h->list(r.dev, r.pso);
        h->write_ptr(kArray, r.online);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{r.root}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(r.online))});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootUnorderedAccessView,
                     {{1}, Harness::wide(h->gpu_va(r.out) + result * WindowCopyRig::kResultBytes)});
        (void)h->com(list, GraphicsCommandListSlot::ExecuteIndirect,
                     {{signature}, {1}, {args}, Harness::wide(0), {counted ? args : 0},
                      Harness::wide(256)});
        h->transition(list, r.out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{r.readback}, Harness::wide(0), {r.out}, Harness::wide(0),
                      Harness::wide(2 * WindowCopyRig::kResultBytes)});
        h->transition(list, r.out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        // No groups (no commands, with the count): the output keeps its zeros.
        h->run_closed(r.dev, r.queue, list);
        EXPECT_NE(r.result(result), WindowCopyRig::expected(views));
        if (counted) {
            h->w32(mapped + 256, 1);
        } else {
            for (u32 word = 0; word < 3; ++word) h->w32(mapped + word * 4u, 1);
        }
        h->run_closed(r.dev, r.queue, list);
        EXPECT_EQ(r.result(result), WindowCopyRig::expected(views));
    }
    EXPECT_EQ(frontend.m_close_translated.load() - before.translated, translating ? 2u : 0u);
    EXPECT_EQ(frontend.m_close_fallbacks.load(), before.fallbacks);
    EXPECT_EQ(frontend.m_close_stale.load(), before.stale);
}

// Learn (D3D12_HEAP_FLAG_CREATE_NOT_ZEROED): without the flag a new
// resource's memory is zero. A buffer made while a replay is held takes its
// fill behind that work and in front of the list that writes and reads it.
TEST_P(D3D12MetalTest, BufferMadeBesideAReplayIsZeroForTheNextList) {
    constexpr u64 kBytes = 65536;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, kBytes);
    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 word = 0; word < 64; ++word) h->w32(mapped + word * 4u, 0xA5A5A5A5u);
    const GuestAddr list = h->list(dev, 0);
    auto& frontend = h->manager->frontend();
    if (!frontend.async_submit()) GTEST_SKIP() << "requires the submission thread";
    std::promise<void> release;
    auto gate = release.get_future().share();
    frontend.submit_async([gate] { gate.wait(); });
    // Held for at most this long: a creation that waits for the replay still
    // ends, and fails the check below.
    std::atomic<bool> released{false};
    std::thread opener([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        released.store(true);
        release.set_value();
    });
    const GuestAddr fresh = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                      D3D12_RESOURCE_STATE_COPY_DEST, kBytes);
    const bool overlapped = !released.load();
    opener.join();
    EXPECT_TRUE(overlapped);
    ASSERT_NE(fresh, 0u);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{fresh}, Harness::wide(1024), {upload}, Harness::wide(0), Harness::wide(256)});
    h->transition(list, fresh, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {fresh}, Harness::wide(0), Harness::wide(kBytes)});
    h->run(dev, queue, list);
    const auto bytes = h->read_back(readback, kBytes);
    ASSERT_EQ(bytes.size(), kBytes);
    usize wrong = 0;
    for (usize i = 0; i < bytes.size(); ++i) {
        wrong += bytes[i] != ((i >= 1024 && i < 1280) ? 0xA5u : 0u) ? 1u : 0u;
    }
    EXPECT_EQ(wrong, 0u);
}

// Learn (ID3D12GraphicsCommandList::Reset): a list may be reset as soon as
// ExecuteCommandLists returns, before the GPU has run it; the execution
// still runs what was recorded before the Reset.
TEST_P(D3D12MetalTest, CloseTranslatedListRunsWhatWasRecordedBeforeAnImmediateReset) {
    WindowCopyRig r(*h, GetParam());
    r.build();
    if (HasFatalFailure()) return;
    Frontend& frontend = h->manager->frontend();
    const CloseCounts before(frontend);
    const std::array<u32, WindowCopyRig::kSlots> first{3, 0, 2};
    const std::array<u32, WindowCopyRig::kSlots> second{1, 2, 3};
    r.point(0, first);
    r.point(1, second);
    const GuestAddr list = h->list(r.dev, r.pso);
    r.record(list, 0, 0);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
    h->write_ptr(kArray + 0x100, list);
    (void)h->com(r.queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray + 0x100}});
    const GuestAddr allocator =
        h->made(h->com(r.dev, DeviceSlot::CreateCommandAllocator,
                       {{D3D12_COMMAND_LIST_TYPE_DIRECT}, {h->iid(IID_ID3D12COMMANDALLOCATOR)},
                        {kOut}}));
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Reset, {{allocator}, {r.pso}}), S_OK);
    r.record(list, 1, 1);
    h->run(r.dev, r.queue, list);
    EXPECT_EQ(r.result(0), WindowCopyRig::expected(first));
    EXPECT_EQ(r.result(1), WindowCopyRig::expected(second));
    frontend.drain_close_translations();
    const bool translating = frontend.close_translating();
    EXPECT_EQ(frontend.m_close_translated.load() - before.translated, translating ? 2u : 0u);
    EXPECT_EQ(frontend.m_close_fallbacks.load(), before.fallbacks);
    EXPECT_EQ(frontend.m_close_stale.load(), before.stale);
}

// A list whose replay waits for the GPU (a D24S8 plane copied to a buffer
// is converted on the CPU once the GPU is done with the texture) cannot be
// captured ahead of its execution: it falls back to replay at execute, with
// the same result (Learn, "Subresources": plane 0 depth, 1 stencil; a D24
// value 1.0 is 0xFFFFFF in bits 0-23 of an R32_TYPELESS footprint).
TEST_P(D3D12MetalTest, CloseTranslationLeavesACpuReadbackListToTheReplay) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    Frontend& frontend = h->manager->frontend();
    const CloseCounts before(frontend);
    const GuestAddr depth = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, DXGI_FORMAT_D24_UNORM_S8_UINT,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const GuestAddr depth_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr stencil_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST, 1024);
    const GuestAddr dsvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
    const u64 dsv = h->cpu_start(dsvs);
    (void)h->com(dev, DeviceSlot::CreateDepthStencilView, {{depth}, {0}, {dsv}});
    const GuestAddr list = h->list(dev);
    (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                 {{dsv}, {D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL},
                  {std::bit_cast<u32>(1.0f)}, {0x5A}, {0}, {0}});
    h->transition(list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, depth_out, depth, DXGI_FORMAT_R32_TYPELESS, 4, 4, 0);
    h->copy_to_footprint(list, stencil_out, depth, DXGI_FORMAT_R8_TYPELESS, 4, 4, 1);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
    frontend.drain_close_translations();
    const bool translating = frontend.close_translating();
    EXPECT_EQ(frontend.m_close_translated.load(), before.translated);
    EXPECT_EQ(frontend.m_close_fallbacks.load() - before.fallbacks, translating ? 1u : 0u);
    h->run_closed(dev, queue, list);
    const std::vector<u8> depths = h->read_back(depth_out, 1024);
    const std::vector<u8> stencils = h->read_back(stencil_out, 1024);
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            u32 d = 0;
            std::memcpy(&d, depths.data() + y * 256u + x * 4u, 4);
            EXPECT_EQ(d, 0xFFFFFFu) << x << "," << y;
            EXPECT_EQ(stencils[y * 256u + x], 0x5A) << x << "," << y;
        }
    }
}

TEST_P(D3D12MetalTest, ClosedDrawReadsRewrittenCbv) {
    constexpr u32 width = 2;
    constexpr u32 format = DXGI_FORMAT_R32_FLOAT;
    constexpr u32 pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr u32 cbv_alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    constexpr GuestAddr view = kData + 0x17200;
    constexpr GuestAddr scissor = kData + 0x17240;
    constexpr GuestAddr clear = kData + 0x17320;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.shader_visibility = D3D12_SHADER_VISIBILITY_PIXEL;
    RootDescriptorRange selectors;
    selectors.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    selectors.num_descriptors = 1;
    RootDescriptorRange textures;
    textures.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    textures.num_descriptors = ~0u;
    textures.register_space = 1;
    textures.offset_in_descriptors_from_table_start = 1;
    table.ranges = {selectors, textures};
    RootSignatureDesc rs;
    rs.parameters = {table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    constexpr GuestAddr ps = kShader + 0x1000;
    ASSERT_TRUE(h->memory.write_bytes(kShader, heapwin_vs_full, sizeof(heapwin_vs_full)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(ps, heapwin_ps_depth_read, sizeof(heapwin_ps_depth_read)).is_ok());
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(heapwin_vs_full));
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, ps);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(heapwin_ps_depth_read));
    h->w32(kDesc + gl.BlendState_RenderTarget + blend.RenderTargetWriteMask,
           D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, ~0u);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, format);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);
    const auto texture = [&] {
        return h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, width, width, format,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    };
    const GuestAddr color = texture();
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, pitch * width);
    const GuestAddr rtv_heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false);
    const u64 rtv = h->cpu_start(rtv_heap);
    const u64 rtv_input = rtv + h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                     {{D3D12_DESCRIPTOR_HEAP_TYPE_RTV}});
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, true);
    const u64 heap_cpu = h->cpu_start(heap);
    const u64 increment = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                 {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    constexpr std::array<float, 2> levels{0.25f, 0.75f};
    for (usize i = 0; i < levels.size(); ++i) {
        const GuestAddr input = texture();
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{input}, {0}, {rtv_input}});
        const std::array<float, 4> rgba{levels[i], 0.0f, 0.0f, 1.0f};
        ASSERT_TRUE(h->memory.write_bytes(clear, reinterpret_cast<const u8*>(rgba.data()),
                                           sizeof(rgba)).is_ok());
        const GuestAddr init = h->list(dev, 0);
        (void)h->com(init, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv_input}, {clear}, {0}, {0}});
        h->transition(init, input, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        h->run(dev, queue, init);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{input}, {0}, {heap_cpu + (1u + i) * increment}});
    }
    const GuestAddr constants = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, 3u * cbv_alignment);
    ASSERT_EQ(h->com(constants, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    h->w32(mapped, 0);
    h->w32(mapped + cbv_alignment, 1);
    (void)h->com(constants, ResourceSlot::Unmap, {{0}, {0}});
    h->write_ptr(kArray, heap);
    h->write_ptr(kArray + 0x20, rtv);
    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    h->zero(view, vp.size);
    h->w32(view + vp.Width, std::bit_cast<u32>(static_cast<float>(width)));
    h->w32(view + vp.Height, std::bit_cast<u32>(static_cast<float>(width)));
    h->w32(view + vp.MaxDepth, std::bit_cast<u32>(1.0f));
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->zero(scissor, rect.size);
    h->w32(scissor + rect.right, width);
    h->w32(scissor + rect.bottom, width);
    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                 {{0}, Harness::wide(h->gpu_start(heap))});
    (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {view}});
    (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {scissor}});
    (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                 {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
    (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                 {{1}, {kArray + 0x20}, {0}, {0}});
    for (u32 i = 0; i < 2; ++i) {
        (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{3}, {1}, {0}, {0}});
    }
    h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, readback, color, format, width, width);
    h->transition(list, color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
    namespace fp = ::vitreo::graphics::frame_profile;
    const bool profile_was_on = fp::enabled();
    fp::set_enabled_for_testing(true);
    const auto& cbv = layout::D3D12_CONSTANT_BUFFER_VIEW_DESC[GetParam()];
    // Reuse the same closed list for two different CBV ranges, then clear
    // the previous binding with a null CBV. A null read selects texture 0.
    for (u32 i : {0u, 1u, 2u}) {
        const bool null_view = i == 2u;
        h->zero(kDesc, cbv.size);
        h->w64(kDesc + cbv.BufferLocation, null_view ? 0 : h->gpu_va(constants) + i * cbv_alignment);
        h->w32(kDesc + cbv.SizeInBytes, (i == 1u ? 2u : 1u) * cbv_alignment);
        (void)h->com(dev, DeviceSlot::CreateConstantBufferView, {{kDesc}, {heap_cpu}});
        (void)fp::take();
        h->run_closed(dev, queue, list);
        const auto snap = fp::take();
        const auto uses = snap.counters[static_cast<usize>(fp::Counter::CbvPayloadUploadHits)];
        // Counted at Close, with the profile off, for a translated list.
        if (!h->manager->frontend().close_translating()) {
            EXPECT_EQ(uses != 0, switches::d3d12::d3d12_reuse_graphics_cbv_payloads.enabled());
        }
        const auto bytes = h->read_back(readback, pitch * width);
        for (u32 y = 0; y < width; ++y) {
            for (u32 x = 0; x < width; ++x) {
                float pixel = 0.0f;
                std::memcpy(&pixel, bytes.data() + y * pitch + x * sizeof(pixel), sizeof(pixel));
                EXPECT_EQ(pixel, levels[i == 1u ? 1u : 0u]);
            }
        }
    }
    fp::set_enabled_for_testing(profile_was_on);
}

// The cs_5_1 shader from the binding probe reads a typed texture at u0 and
// stores its bits to the root UAV at u3. The typed texture is the only
// descriptor table. Each dispatch must resolve only the dirty descriptor
// its table can read, even when other live descriptors share the heap.
TEST_P(D3D12MetalTest, BoundedTypedUavTableReadsTheCopiedDescriptor) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    // d3d12_a09_binding_probe.expected, R32G32B32A32_FLOAT texels 0..3.
    constexpr std::array<u32, 16> texels{
        0x3f800000u, 0xc0200000u, 0x3ec00000u, 0x44800000u,
        0x3f000000u, 0x80000000u, 0x477fe000u, 0x40500000u,
        0xc0e00000u, 0x3e000000u, 0x42c80000u, 0xbf400000u,
        0x40000000u, 0x41180000u, 0xc2040000u, 0x3d800000u,
    };
    constexpr usize bytes = sizeof(texels);
    auto deferred_texels = texels;
    deferred_texels[0] = texels[4];
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootDescriptorRange range;
    range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range.num_descriptors = 1;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.ranges = {range};
    RootParameter output;
    output.parameter_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
    output.shader_register = 3;
    RootSignatureDesc rs;
    rs.parameters = {table, output};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(h->memory.write_bytes(kShader, binding_cs_load_f,
                                      sizeof(binding_cs_load_f)).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(binding_cs_load_f));
    const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);

    const GuestAddr texture = h->cpu_texture(dev, DXGI_FORMAT_R32G32B32A32_FLOAT,
        4, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ASSERT_NE(texture, 0u);
    const GuestAddr deferred = h->cpu_texture(dev, DXGI_FORMAT_R32G32B32A32_FLOAT,
        4, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ASSERT_NE(deferred, 0u);
    const GuestAddr src = kData + 0x18000;
    ASSERT_TRUE(h->memory.write_bytes(src, reinterpret_cast<const u8*>(texels.data()),
                                      bytes).is_ok());
    ASSERT_EQ(h->com(texture, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {src}, {bytes}, {bytes}}), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(src, reinterpret_cast<const u8*>(deferred_texels.data()),
                                      bytes).is_ok());
    ASSERT_EQ(h->com(deferred, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {src}, {bytes}, {bytes}}), S_OK);
    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, bytes,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                        D3D12_RESOURCE_STATE_COPY_DEST, bytes);
    const GuestAddr online = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const GuestAddr offline = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false);
    const u64 stride = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                              {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    ASSERT_NE(stride, 0u);
    const u64 online_cpu = h->cpu_start(online);
    const u64 online_gpu = h->gpu_start(online);
    const u64 offline_cpu = h->cpu_start(offline);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_TEXTURE2D);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{texture}, {0}, {kDesc}, {offline_cpu}});
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{deferred}, {0}, {kDesc}, {online_cpu}});

    const auto run_and_check = [&](GuestAddr list, const auto& expected_texels,
                                   u64 expected_resolves) {
        namespace fp = ::vitreo::graphics::frame_profile;
        const bool profile_enabled = fp::enabled();
        fp::set_enabled_for_testing(true);
        (void)fp::take();
        h->run_closed(dev, queue, list);
        const auto profile = fp::take();
        fp::set_enabled_for_testing(profile_enabled);
        EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)],
                  expected_resolves);
        const auto result = h->read_back(readback, bytes);
        std::array<u32, texels.size()> actual{};
        std::memcpy(actual.data(), result.data(), bytes);
        EXPECT_EQ(actual, expected_texels);
    };

    const auto dispatch = [&](u32 slot, bool first_submission, const auto& expected_texels,
                              u64 expected_resolves, GuestAddr* closed = nullptr) {
        SCOPED_TRACE(slot);
        const GuestAddr list = h->list(dev, pso);
        if (first_submission) {
            for (const GuestAddr resource : {texture, deferred}) {
                h->transition(list, resource, D3D12_RESOURCE_STATE_COMMON,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
        }
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        h->write_ptr(kArray, online);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(online_gpu + slot * stride)});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootUnorderedAccessView,
                     {{1}, Harness::wide(h->gpu_va(out))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                      Harness::wide(bytes)});
        h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        if (first_submission) {
            // Root signature 1.0 descriptors are volatile until submit.
            (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                         {{1}, {online_cpu + slot * stride}, {offline_cpu},
                          {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
        }

        run_and_check(list, expected_texels, expected_resolves);
        if (closed != nullptr) *closed = list;
    };
    dispatch(1, true, texels, 1u);
    dispatch(0, false, deferred_texels, 1u);
    GuestAddr reusable = 0;
    dispatch(1, false, texels, 0u, &reusable);
    ASSERT_NE(reusable, 0u);

    // Root Signature 1.0 allows rewriting the descriptor after the
    // first execution completes. Submit the same closed list again.
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_TEXTURE2D);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{deferred}, {0}, {kDesc}, {offline_cpu}});
    (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                 {{1}, {online_cpu + stride}, {offline_cpu},
                  {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    run_and_check(reusable, deferred_texels, 1u);
    run_and_check(reusable, deferred_texels, 0u);
}

// D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE of R32_FLOAT (WARP and RTX:
// format 41 s2 0x2c8). cs_float_xchg.hlsl compiled as cs_5_0:
//   RWTexture2D<float> t : register(u0); RWBuffer<float> b : register(u1);
//   RWByteAddressBuffer o : register(u2);
//   InterlockedExchange(t[uint2(1, 0)], 2.5f, old_t);
//   InterlockedExchange(b[1], -3.0f, old_b);
//   o.Store4(0, asuint(float4(old_t, old_b, t[uint2(1, 0)], b[1])));
// is imm_atomic_exch on u0 / u1 declared (float) and ld_uav_typed of them
// Learn (InterlockedExchange): the original value comes back and the new
// one is stored, bit for bit. The cs_5_1 shader additionally loads an
// R16_FLOAT texture from the same HLSL array as the atomic texture.
void check_float_uav_exchange(Harness* h, bool is_64bit,
                              std::span<const u8> shader, bool mixed_texture_array) {
    const u32 output_register = mixed_texture_array ? 3u : 2u;
    const usize result_bytes = (mixed_texture_array ? 5u : 4u) * sizeof(float);
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav_range;
    uav_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.num_descriptors = output_register;
    table.ranges = {uav_range};
    RootParameter output;
    output.parameter_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
    output.shader_register = output_register;
    rs.parameters = {table, output};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[is_64bit];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    // u0: a 4x1 R32_FLOAT texture holding 6, 7, 8, 9.
    const GuestAddr texture = h->cpu_texture(dev, DXGI_FORMAT_R32_FLOAT, 4, 1,
                                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ASSERT_NE(texture, 0u);
    const float texels[4] = {6.f, 7.f, 8.f, 9.f};
    const GuestAddr src = kData + 0x18000;
    ASSERT_TRUE(h->memory
                    .write_bytes(src, reinterpret_cast<const u8*>(texels), sizeof(texels))
                    .is_ok());
    ASSERT_EQ(h->com(texture, ResourceSlot::WriteToSubresource,
                     {{0}, {0}, {src}, {16}, {16}}),
              S_OK);
    GuestAddr half_texture = 0;
    if (mixed_texture_array) {
        half_texture = h->cpu_texture(dev, DXGI_FORMAT_R16_FLOAT, 4, 1,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ASSERT_NE(half_texture, 0u);
        constexpr u16 halves[4] = {0u, 0x3e00u, 0u, 0u};  // Binary16 1.5.
        ASSERT_TRUE(h->memory.write_bytes(src, reinterpret_cast<const u8*>(halves),
                                         sizeof(halves)).is_ok());
        ASSERT_EQ(h->com(half_texture, ResourceSlot::WriteToSubresource,
                         {{0}, {0}, {src}, {sizeof(halves)}, {sizeof(halves)}}), S_OK);
    }
    // The last table slot is a buffer with R32_FLOAT elements 10, 11, 12, 13.
    const GuestAddr typed = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                      D3D12_RESOURCE_STATE_COPY_DEST, 256,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const float elements[4] = {10.f, 11.f, 12.f, 13.f};
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2), reinterpret_cast<const u8*>(elements),
                                 sizeof(elements))
                    .is_ok());
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});
    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 256,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);

    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                   output_register + 1u, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    const u64 cpu = h->cpu_start(heap) + increment;
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[is_64bit];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_FLOAT);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_TEXTURE2D);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{texture}, {0}, {kDesc}, {cpu}});
    if (mixed_texture_array) {
        h->w32(kDesc + ul.Format, DXGI_FORMAT_R16_FLOAT);
        (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                     {{half_texture}, {0}, {kDesc}, {cpu + increment}});
    }
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_FLOAT);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 4);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{typed}, {0}, {kDesc}, {cpu + (output_register - 1u) * increment}});
    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{typed}, Harness::wide(0), {upload}, Harness::wide(0), Harness::wide(16)});
    h->transition(list, typed, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    h->transition(list, texture, D3D12_RESOURCE_STATE_COMMON,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (mixed_texture_array) {
        h->transition(list, half_texture, D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    h->write_ptr(kArray, heap);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{0}, Harness::wide(h->gpu_start(heap) + increment)});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootUnorderedAccessView,
                 {{1}, Harness::wide(h->gpu_va(out))});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                  Harness::wide(result_bytes)});
    namespace fp = ::vitreo::graphics::frame_profile;
    const bool profile_enabled = fp::enabled();
    fp::set_enabled_for_testing(true);
    (void)fp::take();
    h->run(dev, queue, list);
    const auto profile = fp::take();
    fp::set_enabled_for_testing(profile_enabled);
    // The table holds only the typed UAV descriptors. The output is a root UAV.
    EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)],
              mixed_texture_array ? output_register : 0u);
    const std::vector<u8> got = h->read_back(readback, result_bytes);
    float words[5] = {};
    std::memcpy(words, got.data(), result_bytes);
    EXPECT_EQ(words[0], 7.f) << "original texel";
    EXPECT_EQ(words[1], 11.f) << "original element";
    EXPECT_EQ(words[2], 2.5f) << "texel after the exchange";
    EXPECT_EQ(words[3], -3.f) << "element after the exchange";
    if (mixed_texture_array) {
        EXPECT_EQ(words[4], 1.5f) << "ordinary R16_FLOAT texel in the same UAV array";
    }
}

TEST_P(D3D12MetalTest, InterlockedExchangeOnR32FloatTypedUavs) {
    check_float_uav_exchange(h.get(), GetParam(), g_sh_cs_float_xchg, false);
}

TEST_P(D3D12MetalTest, InterlockedExchangeOnR32FloatTypedUavsThroughHeap) {
    check_float_uav_exchange(h.get(), GetParam(), binding_cs_float_xchg_51, true);
}

// D3D11.3 15.4.2: a primitive is discarded when one cull distance is
// negative at all of its vertices; Metal has no cull distances, so a plain
// vertex shader writing SV_CullDistance draws through its vertex capture and
// a culling pass C. Left triangle: distances (-1, -1, +1), kept (not every
// vertex is out). Right triangle: (-1, -1, -1), culled. Drawn as a list and,
// the same two triangles, as a strip-free indexed list.
TEST_P(D3D12MetalTest, VertexShaderCullDistanceDiscardsWholePrimitives) {
    constexpr u32 kRt = 4;
    constexpr u32 kRow = 256;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    const std::vector<u8> vs = cull_vertex_shader();
    constexpr GuestAddr kVs = kShader;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kPosName = kData + 0x1A000;
    constexpr GuestAddr kCullName = kData + 0x1A020;
    constexpr GuestAddr kElements = kData + 0x1A100;
    constexpr GuestAddr kView = kData + 0x1A500;
    constexpr GuestAddr kScissor = kData + 0x1A540;
    constexpr GuestAddr kVb = kData + 0x1A580;
    constexpr GuestAddr kIb = kData + 0x1A5A0;
    constexpr GuestAddr kRtvSlot = kData + 0x1A5C0;
    constexpr GuestAddr kClear = kData + 0x1A5E0;
    ASSERT_TRUE(h->memory.write_bytes(kVs, vs.data(), vs.size()).is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPs, sysval::sv_ps_green, sizeof(sysval::sv_ps_green))
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPosName, reinterpret_cast<const u8*>("POSITION"), 9)
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kCullName, reinterpret_cast<const u8*>("CULLIN"), 7)
                    .is_ok());
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    h->zero(kElements, static_cast<usize>(il.size) * 2);
    for (u32 index = 0; index < 2; ++index) {
        const GuestAddr at = kElements + static_cast<GuestAddr>(il.size) * index;
        h->write_ptr(at + il.SemanticName, index == 0 ? kPosName : kCullName);
        h->w32(at + il.Format, index == 0 ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                          : DXGI_FORMAT_R32_FLOAT);
        h->w32(at + il.AlignedByteOffset, index == 0 ? 0u : 16u);
        h->w32(at + il.InputSlotClass, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA);
    }
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kVs);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, vs.size());
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(sysval::sv_ps_green));
    const GuestAddr rt0 = kDesc + gl.BlendState_RenderTarget;
    h->w32(rt0 + blend.SrcBlend, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlend, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
    h->w32(kDesc + gl.InputLayout_NumElements, 2);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    ASSERT_EQ(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                     {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}),
              S_OK)
        << "a vertex shader writing SV_CullDistance";
    const GuestAddr pso = h->read_ptr(kOut);
    // The same shader with CULLIN per instance (slot 1, step rate 1), for
    // the sliced instanced draws below.
    constexpr GuestAddr kElementsInstanced = kData + 0x1A680;
    h->zero(kElementsInstanced, static_cast<usize>(il.size) * 2);
    for (u32 index = 0; index < 2; ++index) {
        const GuestAddr at = kElementsInstanced + static_cast<GuestAddr>(il.size) * index;
        h->write_ptr(at + il.SemanticName, index == 0 ? kPosName : kCullName);
        h->w32(at + il.Format, index == 0 ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                          : DXGI_FORMAT_R32_FLOAT);
        h->w32(at + il.InputSlot, index);
        h->w32(at + il.AlignedByteOffset, 0u);
        h->w32(at + il.InputSlotClass, index == 0
                                           ? D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA
                                           : D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA);
        h->w32(at + il.InstanceDataStepRate, index == 0 ? 0u : 1u);
    }
    h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElementsInstanced);
    ASSERT_EQ(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                     {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}),
              S_OK)
        << "a vertex shader writing SV_CullDistance, cull value per instance";
    const GuestAddr pso_instanced = h->read_ptr(kOut);

    // {x, y, z, w, cull} per vertex.
    const float vertices[6][5] = {
        {-1.f, -3.f, 0.f, 1.f, -1.f}, {-1.f, 3.f, 0.f, 1.f, -1.f},
        {0.f, 0.f, 0.f, 1.f, 1.f},    {1.f, -3.f, 0.f, 1.f, -1.f},
        {1.f, 3.f, 0.f, 1.f, -1.f},   {0.f, 0.f, 0.f, 1.f, -1.f},
    };
    const GuestAddr vbuf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(vbuf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2),
                                 reinterpret_cast<const u8*>(vertices),
                                 sizeof(vertices))
                    .is_ok());
    const u16 indices[6] = {0, 1, 2, 3, 4, 5};
    const u32 indices32[6] = {0, 1, 2, 3, 4, 5};
    const GuestAddr ibuf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(ibuf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2),
                                 reinterpret_cast<const u8*>(indices),
                                 sizeof(indices))
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2) + 64,
                                 reinterpret_cast<const u8*>(indices32),
                                 sizeof(indices32))
                    .is_ok());
    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];
    h->w64(kVb + vb.BufferLocation, h->gpu_va(vbuf));
    h->w32(kVb + vb.SizeInBytes, sizeof(vertices));
    h->w32(kVb + vb.StrideInBytes, 20);
    const auto& ib = layout::D3D12_INDEX_BUFFER_VIEW[GetParam()];
    // The same indexes in a DEFAULT heap, which the CPU cannot read: the
    // draw assembles its primitives on the GPU (view_draw_gpu_assembled)
    // instead of copying the indexes out and waiting.
    const GuestAddr ibuf_default = h->buffer(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, 256);
    constexpr GuestAddr kIbDefault = kData + 0x1A600;
    h->w64(kIbDefault + ib.BufferLocation, h->gpu_va(ibuf_default));
    h->w32(kIbDefault + ib.SizeInBytes, sizeof(indices));
    h->w32(kIbDefault + ib.Format, DXGI_FORMAT_R16_UINT);
    // 32-bit indexes in the same DEFAULT buffer at 64: bounded by the
    // vertex buffer's six vertices on the GPU path.
    constexpr GuestAddr kIb32Default = kData + 0x1A640;
    h->w64(kIb32Default + ib.BufferLocation, h->gpu_va(ibuf_default) + 64);
    h->w32(kIb32Default + ib.SizeInBytes, sizeof(indices32));
    h->w32(kIb32Default + ib.Format, DXGI_FORMAT_R32_UINT);
    h->w64(kIb + ib.BufferLocation, h->gpu_va(ibuf));
    h->w32(kIb + ib.SizeInBytes, sizeof(indices));
    h->w32(kIb + ib.Format, DXGI_FORMAT_R16_UINT);
    // The sliced draws: positions are slot 0 (x, y, z, w of each vertex,
    // stride 20 so the per-vertex cull is skipped), CULLIN per instance in
    // slot 1. Only instance 3 is kept, so the draw is green only if the
    // last slice fetches its own instance's element.
    const float instance_cull[4] = {-1.f, -1.f, -1.f, 1.f};
    const GuestAddr instbuf = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(instbuf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2),
                                 reinterpret_cast<const u8*>(instance_cull),
                                 sizeof(instance_cull))
                    .is_ok());
    constexpr GuestAddr kVbs = kData + 0x1A700;
    h->w64(kVbs + vb.BufferLocation, h->gpu_va(vbuf));
    h->w32(kVbs + vb.SizeInBytes, sizeof(vertices));
    h->w32(kVbs + vb.StrideInBytes, 20);
    h->w64(kVbs + vb.size + vb.BufferLocation, h->gpu_va(instbuf));
    h->w32(kVbs + vb.size + vb.SizeInBytes, sizeof(instance_cull));
    h->w32(kVbs + vb.size + vb.StrideInBytes, 4);

    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    const auto put_f = [&](GuestAddr at, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        h->w32(at, bits);
    };
    put_f(kView + vp.Width, static_cast<float>(kRt));
    put_f(kView + vp.Height, static_cast<float>(kRt));
    put_f(kView + vp.MaxDepth, 1.f);
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.right, kRt);
    h->w32(kScissor + rect.bottom, kRt);
    const float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
    ASSERT_TRUE(h->memory
                    .write_bytes(kClear, reinterpret_cast<const u8*>(clear_rgba),
                                 sizeof(clear_rgba))
                    .is_ok());

    // Modes 4-6 run 4 instances with a pass budget of one instance, so
    // view_draw_gpu_assembled slices the draw into one pass per instance.
    Frontend& frontend = h->manager->frontend();
    const u64 pass_bytes = frontend.m_lowered_pass_bytes;
    bool default_copied = false;
    for (const int mode : {0, 1, 2, 3, 4, 5, 6}) {
        const bool sliced = mode >= 4;
        const bool indexed = mode != 0 && mode != 4;
        const bool default_ib = mode >= 2 && mode != 4;
        const bool index32 = mode == 3 || mode == 6;
        frontend.m_lowered_pass_bytes = sliced ? 256u : pass_bytes;
        SCOPED_TRACE(mode == 0   ? "non-indexed"
                     : mode == 1 ? "indexed, upload heap"
                     : mode == 2 ? "indexed, default heap"
                     : mode == 3 ? "indexed 32-bit, default heap"
                     : mode == 4 ? "sliced instances, non-indexed"
                     : mode == 5 ? "sliced instances, indexed, default heap"
                                 : "sliced instances, indexed 32-bit, default heap");
        const GuestAddr color = h->resource(
            dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt,
            DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        const GuestAddr color_out = h->buffer(
            dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
            kRow * kRt);
        const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
        const u64 rtv = h->cpu_start(rtvs);
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
        h->write_ptr(kRtvSlot, rtv);
        const GuestAddr list = h->list(dev, sliced ? pso_instanced : pso);
        if (default_ib && !default_copied) {
            (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                         {{ibuf_default}, Harness::wide(0), {ibuf}, Harness::wide(0),
                          Harness::wide(64 + sizeof(indices32))});
            h->transition(list, ibuf_default, D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_INDEX_BUFFER);
            default_copied = true;
        }
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects,
                     {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers,
                     {{0}, {sliced ? 2u : 1u}, {sliced ? kVbs : kVb}});
        (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer,
                     {{index32 ? kIb32Default : default_ib ? kIbDefault : kIb}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature,
                     {{root}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtvSlot}, {0}, {0}});
        const u32 instances = sliced ? 4u : 1u;
        if (indexed) {
            (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                         {{6}, {instances}, {0}, {0}, {0}});
        } else {
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced,
                         {{6}, {instances}, {0}, {0}});
        }
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM,
                             kRt, kRt);
        h->run(dev, queue, list);
        const std::vector<u8> pixels = h->read_back(color_out, kRow * kRt);
        const auto at = [&](u32 x, u32 y) {
            u32 got = 0;
            std::memcpy(&got, pixels.data() + y * kRow + x * 4u, 4);
            return got;
        };
        // Row 1 (NDC y 0.25): x 0, 1 inside the kept triangle; 2, 3 inside
        // the culled one. Sliced: instance 3 keeps both triangles.
        EXPECT_EQ(at(0, 1), 0xFF00FF00u);
        EXPECT_EQ(at(1, 1), 0xFF00FF00u);
        EXPECT_EQ(at(2, 1), sliced ? 0xFF00FF00u : 0xFF000000u);
        EXPECT_EQ(at(3, 1), sliced ? 0xFF00FF00u : 0xFF000000u);
    }
    frontend.m_lowered_pass_bytes = pass_bytes;
}

// A cull distance and a clip distance in one register, culled in the draw:
// every vertex keeps its own clip distance whatever corners it also ran
// for the cull test (D3D11.3 15.4.1 clips each primitive by its vertices'
// interpolated distances; 15.4.2 culls by the cull distances). Left
// triangle: cull (-1, -1, +1), kept; clip (-1, -1, +1), so the clip
// distance at x is 2x + 1 and pixel column 0 (x -0.75) is clipped while
// column 1 (x -0.25) is drawn. Right triangle: cull (-1, -1, -1), culled.
TEST_P(D3D12MetalTest, CullInDrawKeepsEachVertexsOwnClipDistance) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    constexpr u32 kRt = 4;
    constexpr u32 kRow = 256;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    const std::vector<u8> vs = cull_clip_vertex_shader();
    constexpr GuestAddr kVs = kShader;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kPosName = kData + 0x1A000;
    constexpr GuestAddr kCullName = kData + 0x1A020;
    constexpr GuestAddr kElements = kData + 0x1A100;
    constexpr GuestAddr kView = kData + 0x1A500;
    constexpr GuestAddr kScissor = kData + 0x1A540;
    constexpr GuestAddr kVb = kData + 0x1A580;
    constexpr GuestAddr kIb = kData + 0x1A5A0;
    constexpr GuestAddr kRtvSlot = kData + 0x1A5C0;
    constexpr GuestAddr kClear = kData + 0x1A5E0;
    ASSERT_TRUE(h->memory.write_bytes(kVs, vs.data(), vs.size()).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPs, sysval::sv_ps_green, sizeof(sysval::sv_ps_green))
                    .is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPosName, reinterpret_cast<const u8*>("POSITION"), 9)
                    .is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kCullName, reinterpret_cast<const u8*>("CULLIN"), 7)
                    .is_ok());
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    h->zero(kElements, static_cast<usize>(il.size) * 2);
    for (u32 index = 0; index < 2; ++index) {
        const GuestAddr at = kElements + static_cast<GuestAddr>(il.size) * index;
        h->write_ptr(at + il.SemanticName, index == 0 ? kPosName : kCullName);
        h->w32(at + il.Format, index == 0 ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                          : DXGI_FORMAT_R32G32_FLOAT);
        h->w32(at + il.AlignedByteOffset, index == 0 ? 0u : 16u);
        h->w32(at + il.InputSlotClass, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA);
    }
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kVs);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, vs.size());
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(sysval::sv_ps_green));
    const GuestAddr rt0 = kDesc + gl.BlendState_RenderTarget;
    h->w32(rt0 + blend.SrcBlend, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlend, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
    h->w32(kDesc + gl.InputLayout_NumElements, 2);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    ASSERT_EQ(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                     {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}),
              S_OK);
    const GuestAddr pso = h->read_ptr(kOut);

    // {x, y, z, w, cull, clip} per vertex.
    const float vertices[6][6] = {
        {-1.f, -3.f, 0.f, 1.f, -1.f, -1.f}, {-1.f, 3.f, 0.f, 1.f, -1.f, -1.f},
        {0.f, 0.f, 0.f, 1.f, 1.f, 1.f},     {1.f, -3.f, 0.f, 1.f, -1.f, 1.f},
        {1.f, 3.f, 0.f, 1.f, -1.f, 1.f},    {0.f, 0.f, 0.f, 1.f, -1.f, 1.f},
    };
    const GuestAddr vbuf =
        h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(vbuf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
                                      reinterpret_cast<const u8*>(vertices), sizeof(vertices))
                    .is_ok());
    const u16 indices[6] = {0, 1, 2, 3, 4, 5};
    const GuestAddr ibuf =
        h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(ibuf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
                                      reinterpret_cast<const u8*>(indices), sizeof(indices))
                    .is_ok());
    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];
    h->w64(kVb + vb.BufferLocation, h->gpu_va(vbuf));
    h->w32(kVb + vb.SizeInBytes, sizeof(vertices));
    h->w32(kVb + vb.StrideInBytes, 24);
    const auto& ib = layout::D3D12_INDEX_BUFFER_VIEW[GetParam()];
    h->w64(kIb + ib.BufferLocation, h->gpu_va(ibuf));
    h->w32(kIb + ib.SizeInBytes, sizeof(indices));
    h->w32(kIb + ib.Format, DXGI_FORMAT_R16_UINT);
    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    const auto put_f = [&](GuestAddr at, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        h->w32(at, bits);
    };
    put_f(kView + vp.Width, static_cast<float>(kRt));
    put_f(kView + vp.Height, static_cast<float>(kRt));
    put_f(kView + vp.MaxDepth, 1.f);
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.right, kRt);
    h->w32(kScissor + rect.bottom, kRt);
    const float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
    ASSERT_TRUE(h->memory.write_bytes(kClear, reinterpret_cast<const u8*>(clear_rgba),
                                      sizeof(clear_rgba))
                    .is_ok());
    Frontend& frontend = h->manager->frontend();
    // The third run records the same frame on three lists executed in one
    // call (clear; draw; copy out), which replay on parallel workers and
    // must take effect in call order (Frontend::execute_parallel).
    frontend.m_parallel_replay_force = true;
    // The fourth draws two instances of the list, which must cull and keep
    // the same triangles through the default per-corner draw or index decode.
    const char* cull_index_override = std::getenv("VITREO_D3D12_CULL_INDEX");
    for (const int run : {0, 1, 2, 3}) {
        const bool indexed = run != 0;
        const bool split = run == 2;
        const u32 instances = run == 3 ? 2u : 1u;
        SCOPED_TRACE(split ? "indexed, three lists"
                     : run == 3 ? "indexed, two instances"
                     : indexed  ? "indexed"
                                : "non-indexed");
        const u64 parallel_lists = frontend.m_parallel_replay_lists.load();
        const u64 culled_in_draw = frontend.m_cull_in_draw_draws.load();
        const u64 culled_by_index = frontend.m_cull_index_draws.load();
        const GuestAddr color = h->resource(
            dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        const GuestAddr color_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                              D3D12_RESOURCE_STATE_COPY_DEST, kRow * kRt);
        const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
        const u64 rtv = h->cpu_start(rtvs);
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
        h->write_ptr(kRtvSlot, rtv);
        const GuestAddr clear_list = h->list(dev, pso);
        const GuestAddr list = split ? h->list(dev, pso) : clear_list;
        (void)h->com(clear_list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        if (split) {
            ASSERT_EQ(h->com(clear_list, GraphicsCommandListSlot::Close, {}), S_OK);
        }
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVb}});
        (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtvSlot}, {0}, {0}});
        if (indexed) {
            (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                         {{6}, {instances}, {0}, {0}, {0}});
        } else {
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{6}, {1}, {0}, {0}});
        }
        const GuestAddr copy_list = split ? h->list(dev, pso) : list;
        if (split) {
            ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        }
        h->transition(copy_list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(copy_list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM, kRt,
                             kRt);
        if (split) {
            ASSERT_EQ(h->com(copy_list, GraphicsCommandListSlot::Close, {}), S_OK);
            h->write_ptr(kArray, clear_list);
            h->write_ptr(kArray + h->ptr_size(), list);
            h->write_ptr(kArray + 2 * h->ptr_size(), copy_list);
            (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{3}, {kArray}});
            const GuestAddr fence = h->made(
                h->com(dev, DeviceSlot::CreateFence,
                       {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
            ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, Harness::wide(1)}),
                      S_OK);
            ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion, {Harness::wide(1), {0}}),
                      S_OK);
        } else {
            h->run(dev, queue, list);
        }
        const std::vector<u8> pixels = h->read_back(color_out, kRow * kRt);
        const auto at = [&](u32 x, u32 y) {
            u32 got = 0;
            std::memcpy(&got, pixels.data() + y * kRow + x * 4u, 4);
            return got;
        };
        EXPECT_EQ(at(0, 1), 0xFF000000u) << "clipped by its own vertices' distances";
        EXPECT_EQ(at(1, 1), 0xFF00FF00u) << "kept: one corner's cull distance is in";
        EXPECT_EQ(at(2, 1), 0xFF000000u) << "culled";
        EXPECT_EQ(at(3, 1), 0xFF000000u) << "culled";
        EXPECT_EQ(frontend.m_cull_in_draw_draws.load(), culled_in_draw + 1u)
            << "culled in its own vertex stage";
        const bool use_index_pass = cull_index_override != nullptr
            ? std::strcmp(cull_index_override, "0") != 0
            : instances == 1;
        EXPECT_EQ(frontend.m_cull_index_draws.load(), culled_by_index + (use_index_pass ? 1u : 0u));
        EXPECT_EQ(frontend.m_parallel_replay_lists.load(), parallel_lists + (split ? 3u : 0u))
            << "replayed on parallel workers";
    }

    // Both closed lists use the same PSO, index stream and instance range.
    // Their vertex inputs keep opposite triangles, even when worker ordering
    // changes or they are submitted again with new bytes in the same VBs.
    std::array<u16, 48> parallel_indices{};
    for (usize i = 0; i < parallel_indices.size(); ++i) {
        parallel_indices[i] = indices[i % std::size(indices)];
    }
    ASSERT_EQ(h->com(ibuf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
        reinterpret_cast<const u8*>(parallel_indices.data()), sizeof(parallel_indices)).is_ok());
    (void)h->com(ibuf, ResourceSlot::Unmap, {{0}, {0}});
    h->w32(kIb + ib.SizeInBytes, sizeof(parallel_indices));

    float reversed[6][6];
    std::memcpy(reversed, vertices, sizeof(vertices));
    reversed[2][4] = -1.f;
    reversed[5][4] = 1.f;
    std::array<GuestAddr, 2> parallel_vb_data{};
    std::array<GuestAddr, 2> parallel_lists{};
    std::array<GuestAddr, 2> parallel_outputs{};
    for (usize i = 0; i < parallel_lists.size(); ++i) {
        const GuestAddr parallel_vb = h->buffer(
            dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(vertices));
        ASSERT_EQ(h->com(parallel_vb, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        parallel_vb_data[i] = h->read_ptr(kOut2);
        const GuestAddr color = h->resource(
            dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        parallel_outputs[i] = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, kRow * kRt);
        const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
        const u64 rtv = h->cpu_start(rtvs);
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
        h->write_ptr(kRtvSlot, rtv);
        h->w64(kVb + vb.BufferLocation, h->gpu_va(parallel_vb));
        const GuestAddr list = parallel_lists[i] = h->list(dev, pso);
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVb}});
        (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtvSlot}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                     {{parallel_indices.size()}, {2}, {0}, {0}, {0}});
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, parallel_outputs[i], color, DXGI_FORMAT_R8G8B8A8_UNORM,
                             kRt, kRt);
        h->transition(list, color, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
    }
    for (usize i = 0; i < parallel_lists.size(); ++i) {
        h->write_ptr(kArray + i * h->ptr_size(), parallel_lists[i]);
    }
    const GuestAddr fence = h->made(
        h->com(dev, DeviceSlot::CreateFence,
               {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
    for (u64 execution = 0; execution < 2; ++execution) {
        SCOPED_TRACE(execution);
        for (usize i = 0; i < parallel_lists.size(); ++i) {
            const bool keep_left = i == execution;
            const auto* data = reinterpret_cast<const u8*>(keep_left ? vertices : reversed);
            ASSERT_TRUE(h->memory.write_bytes(parallel_vb_data[i], data, sizeof(vertices)).is_ok());
        }
        const u64 parallel_before = frontend.m_parallel_replay_lists.load();
        const u64 corner_before = frontend.m_cull_in_draw_draws.load();
        (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{2}, {kArray}});
        ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, Harness::wide(execution + 1)}),
                  S_OK);
        ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion,
                         {Harness::wide(execution + 1), {0}}), S_OK);
        EXPECT_EQ(frontend.m_parallel_replay_lists.load(), parallel_before + parallel_lists.size());
        EXPECT_EQ(frontend.m_cull_in_draw_draws.load(), corner_before + parallel_lists.size());
        constexpr u32 black = 0xFF000000u;
        constexpr u32 green = 0xFF00FF00u;
        for (usize i = 0; i < parallel_lists.size(); ++i) {
            const auto pixels = h->read_back(parallel_outputs[i], kRow * kRt);
            std::array<u32, kRt> row{};
            std::memcpy(row.data(), pixels.data() + kRow, sizeof(row));
            const std::array<u32, kRt> left{black, green, black, black};
            const std::array<u32, kRt> right{black, black, green, green};
            EXPECT_EQ(row, i == execution ? left : right) << "list " << i;
        }
    }
    if (switches::d3d12::use_cull_peers(48, true) &&
        !switches::d3d12::use_cull_index(true) &&
        frontend.caps().simd_width == 32) {
        const auto* state = frontend.find<PipelineState>(pso, Kind::PipelineState);
        ASSERT_NE(state, nullptr);
        EXPECT_NE(state->vertex_cull.peer_cull_msl.str().find("spvSubgroupShuffle"),
                  std::string::npos);
        EXPECT_TRUE(state->vertex_cull.peer_cull_active.load());
    }
    frontend.m_parallel_replay_force = false;
}

// Cull-distance draws prepared ahead of their render pass (Replayer::
// hoist_window) must each read the state and data of their own draw: a
// vertex-buffer change between two of them, and a copy (with its barrier)
// that rewrites the third one's vertices just before it. Every draw is
// instanced, so each is GPU-assembled and hoistable.
TEST_P(D3D12MetalTest, HoistedCullDistanceDrawsReadTheirOwnInputs) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    constexpr u32 kRt = 4;
    constexpr u32 kRow = 256;
    const char* typed_frames = std::getenv("VITREO_D3D12_TYPED_GRAPHICS_BENCH");
    const int typed_bench = typed_frames ? std::clamp(std::atoi(typed_frames), 0, 60) : 0;
    const char* instance_env = std::getenv("VITREO_D3D12_CULL_BENCH_INSTANCE");
    const bool instance_bench = instance_env != nullptr && std::atoi(instance_env) != 0;
    const bool dependent_reads = instance_bench &&
        std::getenv("VITREO_D3D12_CULL_BENCH_INSTANCE_LOADS") != nullptr;
    const bool fixed_root = dependent_reads &&
        std::getenv("VITREO_D3D12_CULL_BENCH_FIXED_ROOT") != nullptr;
    const bool use_depth = fixed_root || typed_bench;
    const bool varying_root = dependent_reads && !fixed_root;
    constexpr u32 draws = 1500;
    constexpr u32 bytes_per_draw = 4096;
    u64 load_va = 0;
    const bool pad_peers = switches::d3d12::d3d12_vertex_cull_pad_peers.enabled();
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (typed_bench) {
        RootParameter table;
        table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.shader_visibility = D3D12_SHADER_VISIBILITY_VERTEX;
        RootDescriptorRange srv;
        srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv.num_descriptors = UINT32_MAX;
        table.ranges = {srv};
        rs.parameters = {table};
    } else if (dependent_reads) {
        RootParameter srv;
        srv.parameter_type = D3D12_ROOT_PARAMETER_TYPE_SRV;
        srv.shader_visibility = D3D12_SHADER_VISIBILITY_VERTEX;
        rs.parameters = {srv};
        const u32 byte_count = (draws + 1) * bytes_per_draw;
        const GuestAddr buffer = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, byte_count);
        ASSERT_EQ(h->com(buffer, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        std::vector<u32> words(byte_count / sizeof(u32));
        u32 rng = 12345;
        for (u32& word : words) {
            rng = rng * 1664525u + 1013904223u;
            word = (rng >> 8) & 4092u;
        }
        for (auto it = words.end() - bytes_per_draw / sizeof(u32); it != words.end(); ++it) {
            *it |= 0x80000000u;
        }
        ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
            reinterpret_cast<const u8*>(words.data()), byte_count).is_ok());
        (void)h->com(buffer, ResourceSlot::Unmap, {{0}, {0}});
        load_va = h->gpu_va(buffer);
    }
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    const std::vector<u8> vs = typed_bench ? typed_cull_vertex_shader() : cull_vertex_shader();
    constexpr GuestAddr kVs = kShader;
    constexpr GuestAddr kPs = kShader + 0x3000;
    constexpr GuestAddr kPosName = kData + 0x1A000;
    constexpr GuestAddr kCullName = kData + 0x1A020;
    constexpr GuestAddr kElements = kData + 0x1A100;
    constexpr GuestAddr kView = kData + 0x1A500;
    constexpr GuestAddr kScissor = kData + 0x1A540;
    constexpr GuestAddr kVbLeft = kData + 0x1A580;
    constexpr GuestAddr kVbNone = kData + 0x1A5A0;
    constexpr GuestAddr kVbCopied = kData + 0x1A5C0;
    constexpr GuestAddr kRtvSlot = kData + 0x1A5E0;
    constexpr GuestAddr kDsvSlot = kRtvSlot + sizeof(u64);
    constexpr GuestAddr kClear = kData + 0x1A600;
    constexpr GuestAddr kVbMixed = kData + 0x1A680;
    constexpr GuestAddr kInstanceView = kData + 0x1A6A0;
    constexpr GuestAddr kVbExceptional = kData + 0x1A6C0;
    constexpr GuestAddr kVbPredicate = kData + 0x1A6E0;
    ASSERT_TRUE(h->memory.write_bytes(kVs, vs.data(), vs.size()).is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPs, sysval::sv_ps_green, sizeof(sysval::sv_ps_green))
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kPosName, reinterpret_cast<const u8*>("POSITION"), 9)
                    .is_ok());
    ASSERT_TRUE(h->memory
                    .write_bytes(kCullName, reinterpret_cast<const u8*>("CULLIN"), 7)
                    .is_ok());
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    h->zero(kElements, static_cast<usize>(il.size) * 2);
    for (u32 index = 0; index < 2; ++index) {
        const GuestAddr at = kElements + static_cast<GuestAddr>(il.size) * index;
        h->write_ptr(at + il.SemanticName, index == 0 ? kPosName : kCullName);
        h->w32(at + il.Format, index == 0 ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                          : DXGI_FORMAT_R32_FLOAT);
        h->w32(at + il.AlignedByteOffset, index == 0 ? 0u : 16u);
        h->w32(at + il.InputSlotClass, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA);
    }
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kVs);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, vs.size());
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(sysval::sv_ps_green));
    const GuestAddr rt0 = kDesc + gl.BlendState_RenderTarget;
    h->w32(rt0 + blend.SrcBlend, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlend, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
    h->w32(kDesc + gl.InputLayout_NumElements, 2);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, DXGI_FORMAT_R8G8B8A8_UNORM);
    if (use_depth) {
        const auto& depth = layout::D3D12_DEPTH_STENCIL_DESC[GetParam()];
        h->w32(kDesc + gl.DepthStencilState + depth.DepthEnable, 1);
        h->w32(kDesc + gl.DepthStencilState + depth.DepthWriteMask, D3D12_DEPTH_WRITE_MASK_ALL);
        h->w32(kDesc + gl.DepthStencilState + depth.DepthFunc, D3D12_COMPARISON_FUNC_ALWAYS);
        h->w32(kDesc + gl.DSVFormat, DXGI_FORMAT_D32_FLOAT);
    }
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    ASSERT_EQ(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                     {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}),
              S_OK);
    const GuestAddr pso = h->read_ptr(kOut);

    GuestAddr primitive_pso = 0;
    if (pad_peers) {
        // Keep only primitive 10. It would move to 11 if the preceding
        // dummy triangle were allowed to change SV_PrimitiveID.
        std::vector<u32> tokens{
            0x00000040u, 0u,
            0x04000063u, 0x00101012u, 0u, 7u, // dcl_input_ps_sgv v0.x, primitive_id
            0x03000065u, 0x001020F2u, 0u,     // dcl_output o0
            0x02000068u, 1u,                 // dcl_temps 1
            0x07000020u, 0x00100012u, 0u, 0x0010100Au, 0u, 0x00004001u, 10u, // ieq r0.x, v0.x, l(10)
            0x0300000Du, 0x0010000Au, 0u,     // discard_z r0.x
            0x08000036u, 0x001020F2u, 0u, 0x00004002u,
            0u, 0x3F800000u, 0u, 0x3F800000u, // mov o0, l(0,1,0,1)
            0x0100003Eu,                      // ret
        };
        tokens[1] = static_cast<u32>(tokens.size());
        const auto shader = so_dxbc(tokens, {{"SV_PrimitiveID", 0, 7, 1, 0, 1}},
                                    {{"SV_Target", 0, 0, 3, 0, 0xF}});
        constexpr GuestAddr kPrimitivePs = kShader + 0x3400;
        ASSERT_TRUE(h->memory.write_bytes(kPrimitivePs, shader.data(), shader.size()).is_ok());
        h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPrimitivePs);
        h->write_ptr(kDesc + gl.PS_BytecodeLength, shader.size());
        primitive_pso = h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
            {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
        ASSERT_NE(primitive_pso, 0u);
        h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
        h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(sysval::sv_ps_green));
    }

    const auto make_pso = [&](const std::vector<u8>& shader) {
        EXPECT_LE(shader.size(), kPs - kVs);
        EXPECT_TRUE(h->memory.write_bytes(kVs, shader.data(), shader.size()).is_ok());
        h->write_ptr(kDesc + gl.VS_BytecodeLength, shader.size());
        return h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
            {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    };
    const GuestAddr positive_pso = make_pso(cull_vertex_shader(1.f));
    const GuestAddr negative_pso = make_pso(cull_vertex_shader(-1.f));
    const GuestAddr saturated_pso = make_pso(cull_vertex_shader({}, true));
    const GuestAddr mul_saturated_pso = make_pso(cull_vertex_shader(2.f, true, CullDistanceOp::Multiply));
    const GuestAddr select_kept_pso = make_pso(cull_vertex_shader(1.f, false, CullDistanceOp::Select));
    const GuestAddr select_cull_pso = make_pso(cull_vertex_shader(1.f, false, CullDistanceOp::Select, -1.f));
    const GuestAddr select_saturated_pso =
        make_pso(cull_vertex_shader(-1.f, true, CullDistanceOp::Select, -2.f));
    ASSERT_NE(positive_pso, 0u);
    ASSERT_NE(negative_pso, 0u);
    ASSERT_NE(saturated_pso, 0u);
    ASSERT_NE(mul_saturated_pso, 0u);
    ASSERT_NE(select_kept_pso, 0u);
    ASSERT_NE(select_cull_pso, 0u);
    ASSERT_NE(select_saturated_pso, 0u);

    GuestAddr instance_branch_pso = 0;
    GuestAddr vertex_branch_pso = 0;
    GuestAddr volatile_root = 0;
    GuestAddr volatile_pso = 0;
    std::array<GuestAddr, 2> step_psos{};
    if (instance_bench) {
        const char* work = std::getenv("VITREO_D3D12_CULL_BENCH_INSTANCE_STEPS");
        const u32 steps = work ? static_cast<u32>(std::clamp(std::atoi(work), 0, 96)) : 0u;
        const auto branch_shader =
            cull_vertex_shader({}, false, CullDistanceOp::Branch, 0.f, steps, dependent_reads, fixed_root);
        vertex_branch_pso = make_pso(branch_shader);
        ASSERT_NE(vertex_branch_pso, 0u);
        const GuestAddr cull_input = kElements + il.size;
        h->w32(cull_input + il.InputSlot, 1);
        h->w32(cull_input + il.AlignedByteOffset, 0);
        h->w32(cull_input + il.InputSlotClass, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA);
        h->w32(cull_input + il.InstanceDataStepRate, 1);
        instance_branch_pso = make_pso(fixed_root
            ? cull_vertex_shader({}, false, CullDistanceOp::Branch, 0.f, steps, true, true, true)
            : branch_shader);
        ASSERT_NE(instance_branch_pso, 0u);
        if (fixed_root) {
            constexpr GuestAddr kStepName = kCullName + 0x20u;
            ASSERT_TRUE(h->memory.write_bytes(kStepName,
                reinterpret_cast<const u8*>("STEPPROBE"), 10).is_ok());
            const GuestAddr step_input = kElements + 2u * il.size;
            h->zero(step_input, il.size);
            h->write_ptr(step_input + il.SemanticName, kStepName);
            h->w32(step_input + il.Format, DXGI_FORMAT_R32_FLOAT);
            h->w32(step_input + il.InputSlot, 2);
            h->w32(step_input + il.InputSlotClass, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA);
            h->w32(kDesc + gl.InputLayout_NumElements, 3);
            const auto stepped = cull_vertex_shader({}, false, CullDistanceOp::Branch,
                0.f, steps, true, true, true, true);
            for (u32 i = 0; i < step_psos.size(); ++i) {
                h->w32(step_input + il.InstanceDataStepRate, i * 2u);
                step_psos[i] = make_pso(stepped);
                ASSERT_NE(step_psos[i], 0u);
            }
            h->w32(kDesc + gl.InputLayout_NumElements, 2);
            RootDescriptorRange srv;
            srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srv.num_descriptors = 1;
            rs.parameters[0].parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rs.parameters[0].ranges = {srv};
            ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
                      S_OK) << error;
            ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
            volatile_root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
            ASSERT_NE(volatile_root, 0u);
            h->write_ptr(kDesc + gl.pRootSignature, volatile_root);
            volatile_pso = make_pso(cull_vertex_shader({}, false, CullDistanceOp::Branch,
                0.f, 0, true, true, true, false, true));
            ASSERT_NE(volatile_pso, 0u);
            h->write_ptr(kDesc + gl.pRootSignature, root);
        }
    }

    // {x, y, z, w, cull} per vertex: the left triangle (vertices 0-2) and
    // the right one (3-5). One nonnegative vertex keeps the whole triangle.
    const auto triangles = [](float left, float right) {
        std::array<float, 30> v = {
            -1.f, -3.f, 0.f, 1.f, left,  -1.f, 3.f, 0.f, 1.f, left,
            0.f,  0.f,  0.f, 1.f, left,  1.f,  -3.f, 0.f, 1.f, right,
            1.f,  3.f,  0.f, 1.f, right, 0.f,  0.f,  0.f, 1.f, right};
        return v;
    };
    const auto upload = [&](const std::array<float, 30>& v) {
        const GuestAddr b = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                      D3D12_RESOURCE_STATE_GENERIC_READ, 256);
        EXPECT_EQ(h->com(b, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        EXPECT_TRUE(h->memory
                        .write_bytes(h->read_ptr(kOut2),
                                     reinterpret_cast<const u8*>(v.data()), sizeof(v))
                        .is_ok());
        return b;
    };
    const GuestAddr left = upload(triangles(1.f, -1.f));
    const GuestAddr none = upload(triangles(-1.f, -1.f));
    const GuestAddr right = upload(triangles(-1.f, 1.f));
    auto mixed_vertices = triangles(-1.f, -1.f);
    mixed_vertices[9] = 1.f;  // Only the left triangle's second corner keeps it.
    const GuestAddr mixed = upload(mixed_vertices);
    // The third draw's vertices: none kept until the copy brings `right`.
    const GuestAddr copied = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                       D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];
    const auto view = [&](GuestAddr at, GuestAddr buffer) {
        h->w64(at + vb.BufferLocation, h->gpu_va(buffer));
        h->w32(at + vb.SizeInBytes, 120);
        h->w32(at + vb.StrideInBytes, 20);
    };
    view(kVbLeft, left);
    view(kVbNone, none);
    view(kVbCopied, copied);
    view(kVbMixed, mixed);
    view(kVbExceptional, upload(triangles(std::numeric_limits<float>::quiet_NaN(), -1.f)));
    view(kVbPredicate, upload(triangles(0.f, -1.f)));

    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    const auto put_f = [&](GuestAddr at, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        h->w32(at, bits);
    };
    put_f(kView + vp.Width, static_cast<float>(kRt));
    put_f(kView + vp.Height, static_cast<float>(kRt));
    put_f(kView + vp.MaxDepth, 1.f);
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.right, kRt);
    h->w32(kScissor + rect.bottom, kRt);
    const float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
    ASSERT_TRUE(h->memory
                    .write_bytes(kClear, reinterpret_cast<const u8*>(clear_rgba),
                                 sizeof(clear_rgba))
                    .is_ok());
    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt, DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr color_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, kRow * kRt);
    const GuestAddr rtvs = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const u64 rtv = h->cpu_start(rtvs);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    h->write_ptr(kRtvSlot, rtv);
    GuestAddr depth = 0;
    GuestAddr depth_out = 0;
    u64 dsv = 0;
    if (use_depth) {
        depth = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, kRt, kRt, DXGI_FORMAT_D32_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        depth_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kRow * kRt);
        dsv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false));
        (void)h->com(dev, DeviceSlot::CreateDepthStencilView, {{depth}, {0}, {dsv}});
        h->write_ptr(kDsvSlot, dsv);
    }

    // The index buffer of the pooled-ids case: the left triangle twice, then
    // the right triangle and two degenerate ones that reach every vertex.
    const u16 index_words[16] = {0, 1, 2, 0, 1, 2, 3, 4, 5, 0, 1, 0, 2, 2, 2, 0};
    const GuestAddr ibuf = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    ASSERT_EQ(h->com(ibuf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory
                    .write_bytes(h->read_ptr(kOut2),
                                 reinterpret_cast<const u8*>(index_words),
                                 sizeof(index_words))
                    .is_ok());
    constexpr GuestAddr kIb = kData + 0x1A640;
    const auto& ib = layout::D3D12_INDEX_BUFFER_VIEW[GetParam()];
    h->w64(kIb + ib.BufferLocation, h->gpu_va(ibuf));
    h->w32(kIb + ib.SizeInBytes, sizeof(index_words));
    h->w32(kIb + ib.Format, DXGI_FORMAT_R16_UINT);
    Frontend& frontend = h->manager->frontend();

    const auto read_pixels = [&](const std::array<u32, kRt>* expected,
                                 float kept_depth = 0.f) {
        const std::vector<u8> pixels = h->read_back(color_out, kRow * kRt);
        if (use_depth) {
            const auto depth_bytes = h->read_back(depth_out, kRow * kRt);
            for (u32 y = 0; y < kRt; ++y) {
                for (u32 x = 0; x < kRt; ++x) {
                    const auto at = y * kRow + x * 4u;
                    u32 color_word = 0;
                    u32 depth_word = 0;
                    std::memcpy(&color_word, pixels.data() + at, 4);
                    std::memcpy(&depth_word, depth_bytes.data() + at, 4);
                    if (expected) EXPECT_EQ(color_word, (*expected)[x]);
                    const u32 expected_color = expected ? (*expected)[x] : color_word;
                    EXPECT_EQ(depth_word, std::bit_cast<u32>(
                        expected_color == 0xFF00FF00u ? kept_depth : 1.f));
                }
            }
        }
        std::array<u32, 4> row{};
        for (u32 x = 0; x < 4; ++x) std::memcpy(&row[x], pixels.data() + kRow + x * 4u, 4);
        return row;
    };
    const auto render = [&](const std::function<void(GuestAddr)>& record,
                            GuestAddr draw_pso = 0,
                            const std::array<u32, kRt>* expected = nullptr,
                            float kept_depth = 0.f, GuestAddr* closed_list = nullptr,
                            GuestAddr draw_root = 0) {
        const GuestAddr list = h->list(dev, draw_pso != 0 ? draw_pso : pso);
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        if (use_depth) {
            (void)h->com(list, GraphicsCommandListSlot::ClearDepthStencilView,
                         {{dsv}, {D3D12_CLEAR_FLAG_DEPTH}, {std::bit_cast<u32>(1.f)}, {0}, {0}, {0}});
        }
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature,
                     {{draw_root ? draw_root : root}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtvSlot}, {0}, {use_depth ? kDsvSlot : 0u}});
        if (dependent_reads && !draw_root) {
            (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootShaderResourceView,
                         {{0}, {load_va, true}});
        }
        record(list);
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM, kRt, kRt);
        h->transition(list, color, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (use_depth) {
            h->transition(list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                          D3D12_RESOURCE_STATE_COPY_SOURCE);
            h->copy_to_footprint(list, depth_out, depth, DXGI_FORMAT_R32_TYPELESS, kRt, kRt);
            h->transition(list, depth, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_DEPTH_WRITE);
        }
        h->run(dev, queue, list);
        if (closed_list) *closed_list = list;
        return read_pixels(expected, kept_depth);
    };
    constexpr u32 kGreen = 0xFF00FF00u;
    constexpr u32 kBlack = 0xFF000000u;
    constexpr std::array<u32, 4> left_only{kGreen, kGreen, kBlack, kBlack};
    constexpr std::array<u32, 4> right_only{kBlack, kBlack, kGreen, kGreen};
    constexpr std::array<u32, 4> both_kept{kGreen, kGreen, kGreen, kGreen};
    constexpr std::array<u32, 4> both_culled{kBlack, kBlack, kBlack, kBlack};

    if (typed_bench) {
        namespace gfx = ::vitreo::graphics;
        namespace fp = gfx::frame_profile;
        const bool packed = std::getenv("VITREO_D3D12_TYPED_GRAPHICS_PACKED") != nullptr;
        const bool vary_cull = std::getenv("VITREO_D3D12_TYPED_GRAPHICS_MIXED") != nullptr;
        constexpr u32 records_per_draw = 256;
        const u32 element_bytes = packed ? 8u : 16u;
        std::vector<u8> records(static_cast<usize>(draws) * records_per_draw * element_bytes);
        const auto half = [](u32 n) -> u16 {
            if (n == 0u) return 0u;
            const u32 exponent = std::bit_width(n) - 1u;
            return static_cast<u16>(((exponent + 15u) << 10u) | ((n << (10u - exponent)) & 1023u));
        };
        u32 rng = 12345u;
        for (u32 draw = 0; draw < draws; ++draw) {
            for (u32 row = 0; row < records_per_draw; ++row) {
                rng = rng * 1664525u + 1013904223u;
                const std::array<u32, 4> v = row < 4u
                    ? std::array<u32, 4>{row == 0u, row == 1u, row == 2u, row == 3u}
                    : std::array<u32, 4>{4u + (rng >> 16u) % (records_per_draw - 4u), 1u, 1u, 1u};
                u8* dst = records.data() + (draw * records_per_draw + row) * element_bytes;
                if (packed) {
                    const std::array<u16, 4> words{half(v[0]), half(v[1]), half(v[2]), half(v[3])};
                    std::memcpy(dst, words.data(), sizeof(words));
                } else {
                    const std::array<float, 4> values{float(v[0]), float(v[1]), float(v[2]), float(v[3])};
                    std::memcpy(dst, values.data(), sizeof(values));
                }
            }
        }
        const GuestAddr source = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, records.size());
        ASSERT_EQ(h->com(source, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2), records.data(), records.size()).is_ok());
        (void)h->com(source, ResourceSlot::Unmap, {{0}, {0}});
        const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, draws, true);
        const u64 stride = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                  {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
        ASSERT_NE(stride, 0u);
        const u64 cpu = h->cpu_start(heap);
        const u64 gpu = h->gpu_start(heap);
        const auto& srv = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
        h->zero(kDesc, srv.size);
        h->w32(kDesc + srv.Format, packed ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT);
        h->w32(kDesc + srv.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + srv.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w32(kDesc + srv.Buffer_NumElements, records_per_draw);
        for (u32 i = 0; i < draws; ++i) {
            h->w64(kDesc + srv.Buffer_FirstElement, i * records_per_draw);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{source}, {kDesc}, {cpu + i * stride}});
        }
        constexpr u32 indices = 3000;
        std::array<u16, indices> elements{};
        for (u32 i = 0; i < indices; ++i) elements[i] = static_cast<u16>(i % 6u);
        const GuestAddr indexed = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(elements));
        ASSERT_EQ(h->com(indexed, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
            reinterpret_cast<const u8*>(elements.data()), sizeof(elements)).is_ok());
        (void)h->com(indexed, ResourceSlot::Unmap, {{0}, {0}});
        h->w64(kIb + ib.BufferLocation, h->gpu_va(indexed));
        h->w32(kIb + ib.SizeInBytes, sizeof(elements));
        auto typed_vertices = vary_cull ? mixed_vertices : triangles(1.f, 1.f);
        // Keep the outer-row sample centers away from the triangle edges.
        // The vertex perturbation must never change their coverage.
        for (u32 vertex = 0; vertex < 6; ++vertex) typed_vertices[vertex * 5u + 1u] *= 2.f;
        view(kVbCopied, upload(typed_vertices));
        const auto& expected = vary_cull ? left_only : both_kept;
        const u64 before_culls = frontend.m_cull_in_draw_draws.load();
        const u64 before_index = frontend.m_cull_index_draws.load();
        fp::set_enabled_for_testing(true);
        (void)fp::take();
        GuestAddr closed = 0;
        EXPECT_EQ(render([&](GuestAddr list) {
            h->write_ptr(kArray, heap);
            (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
            (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbCopied}});
            for (u32 i = 0; i < draws; ++i) {
                (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                             {{0}, Harness::wide(gpu + i * stride)});
                (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                             {{indices}, {2}, {0}, {0}, {0}});
            }
        }, pso, &expected, 0.f, &closed), expected);
        ASSERT_NE(closed, 0u);
        ASSERT_TRUE(frontend.m_backend.wait_idle());
        (void)fp::take();
        u64 wall_ns = 0;
        double gpu_ms = 0.0;
        for (int i = 0; i < typed_bench; ++i) {
            gfx::reset_gpu_busy_for_testing();
            const u64 start = fp::now_ns();
            h->run_closed(dev, queue, closed);
            wall_ns += fp::now_ns() - start;
            // The guest fence may fire before the completion handler has
            // recorded timestamps. Drain before sampling or resetting them.
            ASSERT_TRUE(frontend.m_backend.wait_idle());
            const auto busy = gfx::recent_gpu_busy(gfx::gpu_busy_clock_s());
            EXPECT_GT(busy.busy_ms, 0.0);
            gpu_ms += busy.busy_ms;
        }
        const double wall_ms = static_cast<double>(wall_ns) / 1e6 / typed_bench;
        const auto profile = fp::take();
        fp::set_enabled_for_testing(false);
        EXPECT_EQ(read_pixels(&expected), expected);
        EXPECT_EQ(frontend.m_cull_in_draw_draws.load() - before_culls, draws * (typed_bench + 1u));
        EXPECT_EQ(frontend.m_cull_index_draws.load(), before_index);
        const double replay_ms = static_cast<double>(profile.times[static_cast<usize>(fp::Time::Replay)]) /
            1e6 / typed_bench;
        std::printf("[d3d12-typed-graphics-bench] frames=%d draws=%u corners=%u format=%s cull=%s "
                    "wall=%.3fms/frame replay=%.3fms/frame gpu=%.3fms/frame\n",
                    typed_bench, draws, indices * 2u * draws, packed ? "RGBA16F" : "RGBA32F",
                    vary_cull ? "mixed" : "kept", wall_ms, replay_ms, gpu_ms / typed_bench);
        return;
    }

    if (pad_peers) {
        namespace gfx = ::vitreo::graphics;
        EXPECT_EQ(gfx::padded_cull_corner_count(89), 0u);
        EXPECT_EQ(gfx::padded_cull_corner_count(90), 96u);
        EXPECT_EQ(gfx::padded_cull_corner_count(93), 99u);
        EXPECT_EQ(gfx::padded_cull_corner_count(91), 0u);
        EXPECT_EQ(gfx::padded_cull_corner_count(120), 126u);
        EXPECT_EQ(gfx::padded_cull_corner_count(123), 132u);
        EXPECT_EQ(gfx::padded_cull_corner_count(150), 159u);
        EXPECT_EQ(gfx::padded_cull_corner_count(153), 165u);
        EXPECT_EQ(gfx::padded_cull_corner_count(UINT32_MAX), 0u);

        std::array<u16, 96> padding_indices{};
        const GuestAddr padding_ib = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(padding_indices));
        ASSERT_EQ(h->com(padding_ib, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        const GuestAddr index_data = h->read_ptr(kOut2);
        h->w64(kIb + ib.BufferLocation, h->gpu_va(padding_ib));
        h->w32(kIb + ib.SizeInBytes, sizeof(padding_indices));
        const auto render_padding = [&](GuestAddr draw_pso) {
            return render([&](GuestAddr list) {
                (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbLeft}});
                (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                             {{padding_indices.size()}, {2}, {0}, {0}, {0}});
            }, draw_pso);
        };
        for (const u32 triangle : {10u, 20u, 30u}) {
            SCOPED_TRACE(triangle);
            padding_indices.fill(0);
            padding_indices[triangle * 3u + 1u] = 1;
            padding_indices[triangle * 3u + 2u] = 2;
            ASSERT_TRUE(h->memory.write_bytes(index_data,
                reinterpret_cast<const u8*>(padding_indices.data()), sizeof(padding_indices)).is_ok());
            EXPECT_EQ(render_padding(pso), left_only);
            if (triangle == 10u) EXPECT_EQ(render_padding(primitive_pso), left_only);
        }
        h->w64(kIb + ib.BufferLocation, h->gpu_va(ibuf));
        h->w32(kIb + ib.SizeInBytes, sizeof(index_words));

        const auto* padded = frontend.find<PipelineState>(pso, Kind::PipelineState);
        const auto* primitive = frontend.find<PipelineState>(primitive_pso, Kind::PipelineState);
        ASSERT_TRUE(padded && primitive);
        EXPECT_TRUE(primitive->ps.reads_primitive_id);
        EXPECT_TRUE(primitive->vertex_cull.padded_peer_cull_msl.empty());
        if (switches::d3d12::use_cull_peers(padding_indices.size(), true) &&
            switches::d3d12::d3d12_cull_in_draw.enabled() && frontend.caps().simd_width == 32 &&
            !switches::d3d12::use_cull_index(true)) {
            EXPECT_NE(padded->vertex_cull.padded_peer_cull_msl.str().find("spvSubgroupShuffle"),
                      std::string::npos);
        }
    }

    // Both paths: the capture + pass C path (hoisted, pooled scratch) and
    // the draw culling in its own vertex stage (VITREO_D3D12_CULL_IN_DRAW).
    for (const char* cull_in_draw : {"0", "1"}) {
        SCOPED_TRACE(std::string("VITREO_D3D12_CULL_IN_DRAW=") + cull_in_draw);
        ::setenv("VITREO_D3D12_CULL_IN_DRAW", cull_in_draw, 1);
        const u64 culled_in_draw = frontend.m_cull_in_draw_draws.load();
        // Draw 1 keeps nothing, draw 2 (its vertex buffer changed) the left
        // triangle, draw 3 (after the copy) the right one.
        const auto both = render([&](GuestAddr list) {
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbNone}});
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{6}, {2}, {0}, {0}});
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbLeft}});
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{6}, {2}, {0}, {0}});
            (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                         {{copied}, Harness::wide(0), {right}, Harness::wide(0),
                          Harness::wide(120)});
            h->transition(list, copied, D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbCopied}});
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{6}, {2}, {0}, {0}});
        });
        EXPECT_EQ(both, both_kept);

        // Each draw passes its own primitive ids to pass C from the pooled
        // scratch: draw 1's ids name the left triangle (all culled); draw 2
        // captures every vertex but its primitives are the right triangle,
        // which its vertices cull, and two degenerate ones. Draw 2 reading
        // draw 1's ids would draw the left triangle, which its vertices keep.
        const auto own_ids = render([&](GuestAddr list) {
            (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbNone}});
            (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                         {{6}, {2}, {0}, {0}, {0}});
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbLeft}});
            (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                         {{9}, {2}, {6}, {0}, {0}});
        });
        EXPECT_EQ(own_ids, both_culled);
        if (std::string(cull_in_draw) == "0") {
            EXPECT_FALSE(frontend.m_lowered_scratch.empty())
                << "cull-distance passes take their ids and records from the pooled scratch";
            EXPECT_EQ(frontend.m_cull_in_draw_draws.load(), culled_in_draw);
        } else {
            EXPECT_EQ(frontend.m_cull_in_draw_draws.load(), culled_in_draw + 5u)
                << "every list draw culls in its own vertex stage";
            const auto mixed_result = render([&](GuestAddr list) {
                (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers,
                             {{0}, {1}, {kVbMixed}});
                (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{6}, {2}, {0}, {0}});
            });
            EXPECT_EQ(mixed_result, left_only);
        }
    }
    ::unsetenv("VITREO_D3D12_CULL_IN_DRAW");

    const bool prove_trivial_cull = switches::d3d12::d3d12_prove_trivial_vertex_cull.enabled();
    const bool native_instance_cull = switches::d3d12::use_native_instance_cull(9u) &&
        !switches::d3d12::use_cull_index(true);
    struct CullCase {
        GuestAddr pipeline;
        GuestAddr vertices;
        std::array<u32, 4> expected;
        bool cull_in_draw;
    };
    const CullCase cases[] = {{positive_pso, kVbNone, both_kept,
                               !prove_trivial_cull && !native_instance_cull},
                               {negative_pso, kVbLeft, both_culled, !native_instance_cull},
                               {saturated_pso, kVbExceptional, both_kept, !prove_trivial_cull},
                               {mul_saturated_pso, kVbExceptional, both_kept, !prove_trivial_cull},
                               {select_kept_pso, kVbPredicate, both_kept, !prove_trivial_cull},
                               {select_cull_pso, kVbPredicate, right_only, true},
                               {select_saturated_pso, kVbPredicate, both_kept, !prove_trivial_cull},
                               {pso, kVbMixed, left_only, true}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.pipeline);
        const u64 culls_before = frontend.m_cull_in_draw_draws.load();
        const u64 generated_before = frontend.m_cull_index_draws.load();
        const auto row = render([&](GuestAddr list) {
            (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {c.vertices}});
            (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced, {{9}, {2}, {0}, {0}, {0}});
        }, c.pipeline);
        EXPECT_EQ(row, c.expected);
        EXPECT_EQ(frontend.m_cull_in_draw_draws.load(), culls_before + (c.cull_in_draw ? 1u : 0u));
        if (!c.cull_in_draw) EXPECT_EQ(frontend.m_cull_index_draws.load(), generated_before);
    }

    // A single mixed-sign triangle among fully rejected ones, once within
    // a full subgroup and once across its edge. The nonzero index start
    // changes the IA lookup but not the vertex identity used for sharing.
    constexpr u32 kLargeDraw = switches::d3d12::kAutomaticCullPeerCorners;
    std::array<u16, kLargeDraw + 6> subgroup_indices{};
    const GuestAddr subgroup_ibuf = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(subgroup_indices));
    ASSERT_EQ(h->com(subgroup_ibuf, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr subgroup_data = h->read_ptr(kOut2);
    constexpr GuestAddr kSubgroupIb = kIb + 32;
    h->w64(kSubgroupIb + ib.BufferLocation, h->gpu_va(subgroup_ibuf));
    h->w32(kSubgroupIb + ib.SizeInBytes, sizeof(subgroup_indices));
    h->w32(kSubgroupIb + ib.Format, DXGI_FORMAT_R16_UINT);
    for (const u32 survivor : {24u, 30u, kLargeDraw - 18u}) {
        for (usize i = 0; i < subgroup_indices.size(); ++i) {
            subgroup_indices[i] = static_cast<u16>(3u + i % 3u);
        }
        for (u32 i = 0; i < 3u; ++i) subgroup_indices[6u + survivor + i] = static_cast<u16>(i);
        ASSERT_TRUE(h->memory.write_bytes(subgroup_data,
            reinterpret_cast<const u8*>(subgroup_indices.data()), sizeof(subgroup_indices)).is_ok());
        const u32 draw_size = survivor < 96u ? 96u : kLargeDraw;
        const auto row = render([&](GuestAddr list) {
            (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kSubgroupIb}});
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbMixed}});
            (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                         {{draw_size}, {2}, {6}, {0}, {0}});
        });
        EXPECT_EQ(row, left_only);
    }
    const auto* state = frontend.find<PipelineState>(pso, Kind::PipelineState);
    ASSERT_NE(state, nullptr);
    const bool peer_expected = frontend.caps().simd_width == 32 &&
                               !switches::d3d12::use_cull_index(true) &&
                               switches::d3d12::use_cull_peers(kLargeDraw, true);
    if (peer_expected && !pad_peers) {
        EXPECT_NE(state->vertex_cull.peer_cull_msl.str().find("spvSubgroupShuffle"),
                  std::string::npos);
        EXPECT_TRUE(state->vertex_cull.peer_cull_active.load())
            << "the backend selected the peer-sharing variant";
    }

    // Opt in to many small instanced draws with the same checked output.
    // Run in separate processes with VITREO_D3D12_CULL_INDEX=0 and 1 to
    // compare the per-corner and generated-index paths. A literal shader
    // enables a separate comparison against the ordinary indexed draw.
    const char* bench_env = std::getenv("VITREO_D3D12_CULL_BENCH");
    if (bench_env == nullptr) return;
    const int frames = std::atoi(bench_env);
    if (frames <= 0) return;
    // The mixed workload alternates surviving mixed-sign primitives with
    // fully culled primitives. The default repeats the uniform kept triangle.
    const char* mixed_env = std::getenv("VITREO_D3D12_CULL_BENCH_MIXED");
    const bool mixed_bench = mixed_env != nullptr && std::atoi(mixed_env) != 0;
    const char* literal_env = std::getenv("VITREO_D3D12_CULL_BENCH_LITERAL");
    const bool literal_bench = literal_env != nullptr && std::atoi(literal_env) != 0;
    const char* sat_env = std::getenv("VITREO_D3D12_CULL_BENCH_SAT");
    const bool sat_bench = sat_env != nullptr && std::atoi(sat_env) != 0;
    const GuestAddr bench_pso = instance_bench ? instance_branch_pso
        : sat_bench ? mul_saturated_pso : literal_bench ? positive_pso : pso;
    const GuestAddr bench_vb = mixed_bench ? kVbMixed : kVbLeft;
    const char* visibility = std::getenv("VITREO_D3D12_CULL_BENCH_INSTANCE_VISIBILITY");
    const std::string_view instance_visibility = visibility ? visibility : "half";
    const auto expected_instance_pixels = [&](u32 first) -> const std::array<u32, kRt>& {
        switch (first) {
        case 0: return both_culled;
        case 4: return both_kept;
        case 6: return right_only;
        default: return left_only;
        }
    };
    const u32 first_instance = !instance_bench ? 0u : !fixed_root ? 2u
        : instance_visibility == "culled" ? 0u : instance_visibility == "kept" ? 4u
        : instance_visibility == "right" ? 6u : 2u;
    const auto& bench_expected = fixed_root ? expected_instance_pixels(first_instance)
        : instance_bench || ((literal_bench || sat_bench) && mixed_bench) ? both_kept : left_only;
    const char* instance_repeats = instance_bench
        ? std::getenv("VITREO_D3D12_CULL_BENCH_INSTANCE_REPEATS") : nullptr;
    const u32 repeats = instance_repeats == nullptr ? 64u
        : static_cast<u32>(std::clamp(std::atoi(instance_repeats), 1, 2048));
    const u32 indices = 6u * repeats;
    const bool wide_bench = instance_bench &&
        std::getenv("VITREO_D3D12_CULL_BENCH_R32") != nullptr;
    const bool native_r32 = switches::d3d12::d3d12_native_instance_cull_r32.enabled();
    const u32 width = wide_bench ? sizeof(u32) : sizeof(u16);
    const u32 index_bytes = indices * width;
    std::vector<u8> repeated(index_bytes);
    for (u32 k = 0; k < indices; ++k) {
        const u32 index = instance_bench || mixed_bench ? k % 6u : index_words[k % 6u];
        std::memcpy(repeated.data() + k * width, &index, width);
    }
    const GuestAddr bench_ib = h->buffer(
        dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, index_bytes);
    ASSERT_EQ(h->com(bench_ib, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2), repeated.data(), index_bytes).is_ok());
    h->w64(kIb + ib.BufferLocation, h->gpu_va(bench_ib));
    h->w32(kIb + ib.SizeInBytes, index_bytes);
    h->w32(kIb + ib.Format, wide_bench ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT);
    if (instance_bench) {
        constexpr std::array<u32, 8> base_distances{
            0xBF800000u, 0xBF800001u, 0x3F800000u, 0xBF800001u, 0x3F800000u, 0x3F800001u,
            0xBF800000u, 0x3F800001u,
        };
        std::vector<u32> distances;
        for (u32 i = 0; i < (fixed_root ? draws : 1u); ++i) {
            for (u32 base : base_distances) {
                distances.push_back(fixed_root ? base | (i * bytes_per_draw) : base & ~1u);
            }
        }
        const u32 instance_bytes = static_cast<u32>(distances.size() * sizeof(u32));
        const GuestAddr instances = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, instance_bytes);
        ASSERT_EQ(h->com(instances, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
            reinterpret_cast<const u8*>(distances.data()), instance_bytes).is_ok());
        (void)h->com(instances, ResourceSlot::Unmap, {{0}, {0}});
        h->w64(kInstanceView + vb.BufferLocation, h->gpu_va(instances));
        h->w32(kInstanceView + vb.SizeInBytes, instance_bytes);
        h->w32(kInstanceView + vb.StrideInBytes, sizeof(float));
    }
    const auto frame = [&](u32 draw_count, u32 first_instance, bool flip_last = false,
                           u32 flipped_visible = 2u) {
        const u32 last_start = first_instance == 0 ? flipped_visible : 0u;
        const auto* expected = fixed_root ? &expected_instance_pixels(
            flip_last && first_instance == 0 ? last_start : first_instance) : nullptr;
        return render([&](GuestAddr list) {
            (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {bench_vb}});
            if (instance_bench) {
                (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers,
                             {{1}, {1}, {kInstanceView}});
            }
            for (u32 i = 0; i < draw_count; ++i) {
                if (varying_root) {
                    const u32 slice = flip_last && i + 1 == draw_count ? draws : i;
                    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootShaderResourceView,
                                 {{0}, {load_va + static_cast<u64>(slice) * bytes_per_draw, true}});
                }
                const u32 start = (fixed_root ? i * 8u : 0u) +
                    (flip_last && !varying_root && i + 1u == draw_count
                        ? last_start : first_instance);
                (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                             {{indices}, {2}, {0}, {0}, {start}});
            }
        }, bench_pso, expected);
    };
    const bool instance_prepass = instance_bench && indices >= 1536 &&
        switches::d3d12::d3d12_instance_prepass.enabled() &&
        switches::d3d12::use_native_instance_cull(~0u) &&
        !switches::d3d12::use_cull_index(true);
    const bool generated_indirect = instance_bench && indices >= 1536 &&
        switches::d3d12::d3d12_indirect_instance_cull.enabled() &&
        switches::d3d12::use_native_instance_cull(~0u) &&
        (!wide_bench || native_r32) && !switches::d3d12::use_cull_index(true);
    const bool branch_native = instance_bench && !instance_prepass && !generated_indirect &&
        (!wide_bench || native_r32) &&
        switches::d3d12::use_native_instance_cull(indices, wide_bench) &&
        !switches::d3d12::use_cull_index(true);
    if (instance_bench) {
        const auto& one_kept = fixed_root ? left_only : both_kept;
        EXPECT_EQ(frame(2, 0), both_culled);
        EXPECT_EQ(frame(2, 2), one_kept);
        EXPECT_EQ(frame(2, 0, true), one_kept);
        if (fixed_root) {
            EXPECT_EQ(frame(2, 2, true), left_only);
            EXPECT_EQ(frame(2, 4), both_kept);
            EXPECT_EQ(frame(2, 6), right_only);
            EXPECT_EQ(frame(2, 6, true), right_only);
            EXPECT_EQ(frame(2, 0, true, 6u), right_only);
        }
        const auto branch_draw = [&](GuestAddr branch_pso, u32 first, bool per_instance) {
            return render([&](GuestAddr list) {
                (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbLeft}});
                if (per_instance) {
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers,
                                 {{1}, {1}, {kInstanceView}});
                }
                (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced, {{6}, {2}, {0}, {0}, {first}});
            }, branch_pso);
        };
        EXPECT_EQ(branch_draw(instance_branch_pso, 0, true), both_culled);
        EXPECT_EQ(branch_draw(instance_branch_pso, 2, true), one_kept);
        EXPECT_EQ(branch_draw(vertex_branch_pso, 0, false), left_only);
        const auto* instance_branch = frontend.find<PipelineState>(instance_branch_pso, Kind::PipelineState);
        const auto* vertex_branch = frontend.find<PipelineState>(vertex_branch_pso, Kind::PipelineState);
        ASSERT_TRUE(instance_branch && vertex_branch);
        EXPECT_EQ(instance_branch->vertex_cull.native_instance_pipeline != nullptr, branch_native);
        EXPECT_EQ(instance_branch->vertex_cull.instance_prepass_pipeline != nullptr, instance_prepass);
        EXPECT_EQ(instance_branch->vertex_cull.instance_args_pipeline != nullptr, generated_indirect);
        EXPECT_EQ(instance_branch->vertex_cull.instance_survivor_pipeline != nullptr, generated_indirect);
        EXPECT_EQ(instance_branch->vertex_cull.instance_flags_pipeline != nullptr, instance_prepass);
        EXPECT_EQ(vertex_branch->vertex_cull.instance_prepass_pipeline, nullptr);
        EXPECT_EQ(vertex_branch->vertex_cull.native_instance_pipeline, nullptr);

        if (fixed_root) {
            namespace cull_profile = ::vitreo::graphics::frame_profile;
            cull_profile::set_enabled_for_testing(true);
            (void)cull_profile::take();
            const auto single_instance = [&](u32 first, const std::array<u32, kRt>& expected) {
                return render([&](GuestAddr list) {
                    (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbLeft}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{1}, {1}, {kInstanceView}});
                    for (u32 i = 0; i < 2; ++i) {
                        (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                                     {{indices}, {1}, {0}, {0}, {first}});
                    }
                }, instance_branch_pso, &expected);
            };
            EXPECT_EQ(single_instance(0u, both_culled), both_culled);
            EXPECT_EQ(single_instance(2u, left_only), left_only);
            std::array<char, 2048> single_reasons{};
            cull_profile::format_reasons(single_reasons.data(), single_reasons.size());
            cull_profile::set_enabled_for_testing(false);
            const std::string_view measured_single(single_reasons.data());
            EXPECT_EQ(measured_single.find("cull-instance-survivor=4.0") != std::string_view::npos,
                      generated_indirect);

            constexpr GuestAddr kStepView = kVbPredicate + 0x20u;
            const GuestAddr probe_step = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_STATE_GENERIC_READ, 64);
            ASSERT_EQ(h->com(probe_step, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
            const GuestAddr step_data = h->read_ptr(kOut2);
            for (u32 i = 0; i < 8; ++i) {
                h->w32(step_data + i * sizeof(float), std::bit_cast<u32>(i == 6u ? 1.f : 0.f));
            }
            h->w64(kStepView + vb.BufferLocation, h->gpu_va(probe_step));
            h->w32(kStepView + vb.SizeInBytes, 8u * sizeof(float));
            h->w32(kStepView + vb.StrideInBytes, sizeof(float));
            for (const auto step_pso : step_psos) {
                EXPECT_EQ(render([&](GuestAddr list) {
                    (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbLeft}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{1}, {1}, {kInstanceView}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{2}, {1}, {kStepView}});
                    for (u32 i = 0; i < 2; ++i) {
                        (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                                     {{indices}, {2}, {0}, {0}, {6}});
                    }
                }, step_pso, &right_only), right_only);
                const auto* stepped = frontend.find<PipelineState>(step_pso, Kind::PipelineState);
                ASSERT_NE(stepped, nullptr);
                EXPECT_EQ(stepped->vertex_cull.instance_args_pipeline != nullptr, generated_indirect);
                EXPECT_EQ(stepped->vertex_cull.instance_survivor_pipeline != nullptr, generated_indirect);
            }
            constexpr u32 kProbeStart = 6;
            constexpr u32 kProbeCount = 1536;
            constexpr u32 kProbeBytes = (kProbeStart + kProbeCount) * sizeof(u32);
            const GuestAddr probe_ib = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_STATE_GENERIC_READ, kProbeBytes);
            const GuestAddr probe_vb = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_STATE_GENERIC_READ, 256);
            const auto positions = triangles(1.f, 1.f);
            std::array<float, 35> padded{};
            std::copy(positions.begin(), positions.end(), padded.begin() + 5);
            ASSERT_EQ(h->com(probe_vb, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
            ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
                reinterpret_cast<const u8*>(padded.data()), sizeof(padded)).is_ok());
            view(kVbCopied, probe_vb);
            h->w32(kVbCopied + vb.SizeInBytes, sizeof(padded));
            ASSERT_EQ(h->com(probe_ib, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
            const GuestAddr probe_data = h->read_ptr(kOut2);
            h->w64(kIb + ib.BufferLocation, h->gpu_va(probe_ib));
            h->w32(kIb + ib.SizeInBytes, kProbeBytes);
            h->w32(kIb + ib.Format, DXGI_FORMAT_R32_UINT);
            // Only the requested range's first or last two triangles
            // survive. These independently catch double or omitted StartIndex.
            for (const u32 first : {kProbeStart, kProbeStart + kProbeCount - 6u}) {
                std::array<u32, kProbeStart + kProbeCount> values{};
                for (u32 vertex = 0; vertex < 6; ++vertex) values[first + vertex] = vertex;
                ASSERT_TRUE(h->memory.write_bytes(probe_data,
                    reinterpret_cast<const u8*>(values.data()), sizeof(values)).is_ok());
                EXPECT_EQ(render([&](GuestAddr list) {
                    (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbCopied}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{1}, {1}, {kInstanceView}});
                    for (u32 i = 0; i < 2; ++i) {
                        (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                                     {{kProbeCount}, {2}, {kProbeStart}, {1}, {6}});
                    }
                }, instance_branch_pso, &right_only), right_only);
            }
            h->w64(kIb + ib.BufferLocation, h->gpu_va(bench_ib));
            h->w32(kIb + ib.SizeInBytes, index_bytes);
            h->w32(kIb + ib.Format, wide_bench ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT);

            // Both surviving draws overlap. With always depth, their
            // original order determines which depth remains. Rewriting the
            // same volatile table entry then changes which instance survives
            // when the closed command list is submitted again.
            auto last_vertices = triangles(1.f, 1.f);
            for (u32 vertex = 0; vertex < 6; ++vertex) last_vertices[vertex * 5u + 2u] = 0.5f;
            view(kVbCopied, upload(last_vertices));
            const GuestAddr descriptors = h->heap(
                dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
            const u64 cpu = h->cpu_start(descriptors);
            const u64 gpu = h->gpu_start(descriptors);
            // A zero word keeps the original cull sign. A sign-bit
            // word reverses it, without moving the triangle's position.
            std::array<u32, 2u * bytes_per_draw / sizeof(u32)> signs{};
            std::fill_n(signs.begin() + bytes_per_draw / sizeof(u32),
                        bytes_per_draw / sizeof(u32), 0x80000000u);
            const GuestAddr sign_buffer = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(signs));
            ASSERT_EQ(h->com(sign_buffer, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
            ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
                reinterpret_cast<const u8*>(signs.data()), sizeof(signs)).is_ok());
            (void)h->com(sign_buffer, ResourceSlot::Unmap, {{0}, {0}});
            const auto& srv = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
            const auto write_view = [&](u32 first_element) {
                h->zero(kDesc, srv.size);
                h->w32(kDesc + srv.Format, DXGI_FORMAT_R32_TYPELESS);
                h->w32(kDesc + srv.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
                h->w32(kDesc + srv.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                h->w64(kDesc + srv.Buffer_FirstElement, first_element);
                h->w32(kDesc + srv.Buffer_NumElements, bytes_per_draw / sizeof(u32));
                h->w32(kDesc + srv.Buffer_Flags, D3D12_BUFFER_SRV_FLAG_RAW);
                (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                             {{sign_buffer}, {kDesc}, {cpu}});
            };
            write_view(0);
            GuestAddr closed_list = 0;
            EXPECT_EQ(render([&](GuestAddr list) {
                h->write_ptr(kArray, descriptors);
                (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
                (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                             {{0}, {gpu, true}});
                (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{1}, {1}, {kInstanceView}});
                for (const auto source : {kVbLeft, kVbCopied}) {
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {source}});
                    (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                                 {{indices}, {2}, {0}, {0}, {2}});
                }
            }, volatile_pso, &left_only, 0.5f, &closed_list, volatile_root), left_only);
            ASSERT_NE(closed_list, 0u);
            write_view(bytes_per_draw / sizeof(u32));
            h->run_closed(dev, queue, closed_list);
            EXPECT_EQ(read_pixels(&right_only, 0.5f), right_only);
            const auto* volatile_state =
                frontend.find<PipelineState>(volatile_pso, Kind::PipelineState);
            ASSERT_NE(volatile_state, nullptr);
            EXPECT_EQ(volatile_state->vertex_cull.instance_args_pipeline != nullptr, generated_indirect);
            EXPECT_EQ(volatile_state->vertex_cull.instance_survivor_pipeline != nullptr, generated_indirect);
        }
        if (!fixed_root) {
            // A dummy vertex and six dummy indices make both base adjustments
            // observable. Without StartIndex the triangles are degenerate,
            // and without BaseVertex the first triangle starts at the dummy.
            const GuestAddr offset_vb = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_STATE_GENERIC_READ, 256);
            const auto positions = triangles(1.f, 1.f);
            std::array<float, 35> padded_positions{};
            std::copy(positions.begin(), positions.end(), padded_positions.begin() + 5);
            ASSERT_EQ(h->com(offset_vb, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
            ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
                reinterpret_cast<const u8*>(padded_positions.data()), sizeof(padded_positions)).is_ok());
            view(kVbCopied, offset_vb);
            h->w32(kVbCopied + vb.SizeInBytes, sizeof(padded_positions));

            constexpr std::array<u16, 12> offset_indices{0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5};
            constexpr std::array<u32, 12> index32{0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5};
            const GuestAddr offset_ib = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_STATE_GENERIC_READ, 256);
            ASSERT_EQ(h->com(offset_ib, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
            ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
                reinterpret_cast<const u8*>(offset_indices.data()), sizeof(offset_indices)).is_ok());
            ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2) + 64u,
                reinterpret_cast<const u8*>(index32.data()), sizeof(index32)).is_ok());
            constexpr std::array<u32, 12> wrapping_indices{
                UINT32_MAX, 0, 1, 2, 3, 4, UINT32_MAX, 0, 1, UINT32_MAX - 1u, UINT32_MAX - 1u, 4,
            };
            ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2) + 128u,
                reinterpret_cast<const u8*>(wrapping_indices.data()), sizeof(wrapping_indices)).is_ok());
            for (const bool wide_indices : {false, true}) {
                h->w64(kIb + ib.BufferLocation, h->gpu_va(offset_ib) + (wide_indices ? 64u : 0u));
                h->w32(kIb + ib.SizeInBytes, wide_indices ? sizeof(index32) : sizeof(offset_indices));
                h->w32(kIb + ib.Format, wide_indices ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT);
                const auto corner_before = frontend.m_cull_in_draw_draws.load();
                EXPECT_EQ(render([&](GuestAddr list) {
                    (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbCopied}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{1}, {1}, {kInstanceView}});
                    (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced, {{6}, {2}, {6}, {1}, {2}});
                }, instance_branch_pso), both_kept);
                EXPECT_EQ(frontend.m_cull_in_draw_draws.load(),
                    corner_before + (native_instance_cull && (!wide_indices || native_r32) ? 0u : 1u));
                const auto single_before = frontend.m_cull_in_draw_draws.load();
                EXPECT_EQ(render([&](GuestAddr list) {
                    (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbCopied}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{1}, {1}, {kInstanceView}});
                    (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced, {{6}, {1}, {6}, {1}, {2}});
                }, instance_branch_pso), both_kept);
                EXPECT_EQ(frontend.m_cull_in_draw_draws.load(),
                    single_before + (native_instance_cull && (!wide_indices || native_r32) ? 0u : 1u));
            }
            // A complete R32 span with zero base can use the native route, even
            // with nonzero index-view, starting index and starting instance.
            const auto draw_wide = [&](u32 count, u32 start_index, u32 base_vertex) {
                return render([&](GuestAddr list) {
                    (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVbLeft}});
                    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{1}, {1}, {kInstanceView}});
                    (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                                 {{count}, {2}, {start_index}, {base_vertex}, {2}});
                }, instance_branch_pso);
            };
            const u64 wide_before = frontend.m_cull_in_draw_draws.load();
            EXPECT_EQ(draw_wide(6, 6, 0), both_kept);
            EXPECT_EQ(frontend.m_cull_in_draw_draws.load(),
                      wide_before + (native_instance_cull && native_r32 ? 0u : 1u));
            h->w32(kIb + ib.SizeInBytes, 8u * sizeof(u32));
            const u64 short_before = frontend.m_cull_in_draw_draws.load();
            // Robust fetching makes the missing third index zero, giving a
            // degenerate triangle without reading the bytes beyond this view.
            EXPECT_EQ(draw_wide(3, 6, 0), both_culled);
            EXPECT_EQ(frontend.m_cull_in_draw_draws.load(), short_before + 1u);
            h->w64(kIb + ib.BufferLocation, h->gpu_va(offset_ib) + 128u);
            h->w32(kIb + ib.SizeInBytes, sizeof(wrapping_indices));
            const u64 wrapping_before = frontend.m_cull_in_draw_draws.load();
            // With base 1, UINT32_MAX wraps to the first vertex. UINT32_MAX-1
            // remains out of bounds, so its two guarded pulls make a degenerate.
            EXPECT_EQ(draw_wide(6, 0, 1), both_kept);
            EXPECT_EQ(draw_wide(6, 6, 1), left_only);
            EXPECT_EQ(frontend.m_cull_in_draw_draws.load(),
                      wrapping_before + (native_instance_cull && native_r32 ? 0u : 2u));
            h->w64(kIb + ib.BufferLocation, h->gpu_va(bench_ib));
            h->w32(kIb + ib.SizeInBytes, index_bytes);
            h->w32(kIb + ib.Format, wide_bench ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT);
        }
    }
    EXPECT_EQ(frame(draws, first_instance), bench_expected);
    if (instance_bench) {
        const auto* vertex_variant = frontend.find<PipelineState>(pso, Kind::PipelineState);
        ASSERT_NE(vertex_variant, nullptr);
        EXPECT_EQ(vertex_variant->vertex_cull.native_instance_pipeline, nullptr);
    }
    namespace gfx = ::vitreo::graphics;
    namespace fp = gfx::frame_profile;
    fp::set_enabled_for_testing(true);
    (void)fp::take();
    const u64 start = fp::now_ns();
    double gpu_ms = 0.0;
    const u64 indexed_before = frontend.m_cull_index_draws.load();
    const u64 culls_before = frontend.m_cull_in_draw_draws.load();
    for (int i = 0; i < frames; ++i) {
        gfx::reset_gpu_busy_for_testing();
        EXPECT_EQ(frame(draws, first_instance), bench_expected);
        gpu_ms += gfx::recent_gpu_busy(gfx::gpu_busy_clock_s()).busy_ms;
    }
    if (branch_native) EXPECT_EQ(frontend.m_cull_in_draw_draws.load(), culls_before);
    const double wall_ms = static_cast<double>(fp::now_ns() - start) / 1e6 / frames;
    if (instance_prepass) {
        std::array<char, 8192> reasons{};
        fp::format_reasons(reasons.data(), reasons.size());
        const std::string_view measured(reasons.data());
        const std::string draws_count = std::to_string(static_cast<u64>(frames) * draws);
        EXPECT_NE(measured.find("cull-instance-prepass=" + draws_count + ".0"), std::string_view::npos);
        EXPECT_NE(measured.find("cull-instance-consume=" + draws_count + ".0"), std::string_view::npos);
        EXPECT_NE(measured.find("cull-instance-barrier=" + std::to_string(frames) + ".0"),
                  std::string_view::npos);
    }
    if (generated_indirect) {
        std::array<char, 8192> reasons{};
        fp::format_reasons(reasons.data(), reasons.size());
        const std::string_view measured(reasons.data());
        const std::string count = std::to_string(static_cast<u64>(frames) * draws);
        EXPECT_NE(measured.find("cull-instance-args=" + count + ".0"), std::string_view::npos);
        EXPECT_NE(measured.find("cull-instance-survivor=" + count + ".0"), std::string_view::npos);
        if (fixed_root && switches::d3d12::d3d12_batch_indirect_instance_cull.enabled()) {
            EXPECT_NE(measured.find("cull-instance-args-batch=" + std::to_string(frames) + ".0"),
                      std::string_view::npos);
        } else {
            EXPECT_EQ(measured.find("cull-instance-args-batch="), std::string_view::npos);
        }
    }
    const auto profile = fp::take();
    fp::set_enabled_for_testing(false);
    const double replay_ms = static_cast<double>(
        profile.times[static_cast<usize>(fp::Time::Replay)]) / 1e6 / frames;
    std::printf("[d3d12-cull-bench] frames=%d draws=%u indexed=%llu "
                "wall=%.3fms/frame replay=%.3fms/frame gpu=%.3fms/frame pattern=%s "
                "shader=%s cull-in-draw=%llu\n",
                frames, draws,
                static_cast<unsigned long long>(frontend.m_cull_index_draws.load() -
                                                indexed_before),
                wall_ms, replay_ms, gpu_ms / frames,
                fixed_root ? instance_visibility.data() : mixed_bench ? "mixed" : "uniform-kept",
                instance_bench ? "instance" : sat_bench ? "saturated"
                    : literal_bench ? "literal" : "dynamic",
                static_cast<unsigned long long>(frontend.m_cull_in_draw_draws.load() - culls_before));
}

// Learn ("Hardware Tiers", resource binding): D3D12 has UAVs in every
// stage at every feature level ("Max UAVs in all stages": 8 at tier 1, from
// FL 11_0). The D3D11.0 rule ("u# declared outside the pixel and compute
// stages") must not refuse a D3D12 vertex shader. fl111 vs_uav
// (tools/oracle_probe/d3d11_fl111.hlsl): InterlockedAdd(0, 1), then
// Store(4 + id * 4, id * 3 + 1), at u1 through a descriptor table.
TEST_P(D3D12MetalTest, VertexShaderWritesAUavThroughATable) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav.base_shader_register = 1;
    table.ranges.push_back(uav);
    rs.parameters = {table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    ASSERT_TRUE(h->memory
                    .write_bytes(kShader, fl111::g_vs_uav, sizeof(fl111::g_vs_uav))
                    .is_ok());
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(fl111::g_vs_uav));
    h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    ASSERT_EQ(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                     {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}),
              S_OK);
    const GuestAddr pso = h->read_ptr(kOut);

    const GuestAddr upload =
        h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, 256);
    const GuestAddr data = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                     D3D12_RESOURCE_STATE_COPY_DEST, 256,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    h->zero(h->read_ptr(kOut2), 256);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 64);
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {h->cpu_start(heap)}});

    constexpr GuestAddr kView = kData + 0x1A500;
    constexpr GuestAddr kScissor = kData + 0x1A540;
    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    const auto put_f = [&](GuestAddr at, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        h->w32(at, bits);
    };
    put_f(kView + vp.TopLeftX, 0.f);
    put_f(kView + vp.TopLeftY, 0.f);
    put_f(kView + vp.Width, 16.f);
    put_f(kView + vp.Height, 1.f);
    put_f(kView + vp.MinDepth, 0.f);
    put_f(kView + vp.MaxDepth, 1.f);
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.left, 0);
    h->w32(kScissor + rect.top, 0);
    h->w32(kScissor + rect.right, 16);
    h->w32(kScissor + rect.bottom, 1);

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{data}, Harness::wide(0), {upload}, Harness::wide(0),
                  Harness::wide(256)});
    h->transition(list, data, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
    h->write_ptr(kArray, heap);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                 {{0}, Harness::wide(h->gpu_start(heap))});
    (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
    (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
    (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                 {{D3D_PRIMITIVE_TOPOLOGY_POINTLIST}});
    (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{4}, {1}, {0}, {0}});
    h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                  Harness::wide(256)});
    h->run(dev, queue, list);

    const std::vector<u8> out = h->read_back(readback, 256);
    const auto word = [&](u32 i) {
        u32 v = 0;
        std::memcpy(&v, out.data() + i * 4u, 4);
        return v;
    };
    // The count only bounds below (an implementation may shade a vertex
    // more than once); each vertex's store is exact.
    EXPECT_GE(word(0), 4u);
    for (u32 id = 0; id < 4; ++id) EXPECT_EQ(word(1 + id), id * 3u + 1u) << id;
    EXPECT_EQ(word(5), 0u);
}

// a09 "big" (tools/oracle_probe/d3d12_a09_binding_probe.c; 64/64 on WARP and
// an RTX 4080 SUPER): resource binding tier 2 reads every SRV of an
// unbounded table of 3000 typed-buffer descriptors, the heap read in place.
// The SRV below the table base stays dirty until a later list reaches it.
TEST_P(D3D12MetalTest, UnboundedSrvTableReadsTheWholeHeap) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    constexpr u32 kViews = 3000;
    constexpr u32 kThreadsPerGroup = 64;
    constexpr u32 kDeferredSlot = 1;
    constexpr u32 kSrvBase = 2;
    constexpr u32 kDeferredThread = 1135;
    constexpr u32 kDeferredGroups = kDeferredThread / kThreadsPerGroup + 1;
    constexpr u32 kDeferredElement = kViews - 1;
    static_assert((kDeferredThread * 37u + 5u) % kViews == 0u);
    constexpr u32 kOutputWords = kDeferredGroups * kThreadsPerGroup;
    constexpr usize kOutputBytes = kOutputWords * sizeof(u32);
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter uav_table;
    uav_table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav_table.ranges.push_back(uav);
    RootParameter srv_table;
    srv_table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = 0xFFFFFFFFu;
    srv_table.ranges.push_back(srv);
    rs.parameters = {uav_table, srv_table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(
        h->memory.write_bytes(kShader, binding_cs_big, sizeof(binding_cs_big))
            .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(binding_cs_big));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ,
                                       kViews * 4u);
    const GuestAddr src = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_COPY_DEST, kViews * 4u);
    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kOutputBytes,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, kOutputBytes);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 i = 0; i < kViews; ++i) h->w32(mapped + i * 4u, 0x10000u + i * 7u);

    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews + kSrvBase, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    ASSERT_NE(increment, 0u);
    const u64 cpu = h->cpu_start(heap);
    const u64 gpu = h->gpu_start(heap);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, kOutputWords);
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{out}, {0}, {kDesc}, {cpu}});
    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    const auto write_view = [&](u64 descriptor, u64 first_element,
                                u32 format = DXGI_FORMAT_R32_UINT) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, format);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w64(kDesc + sl.Buffer_FirstElement, first_element);
        h->w32(kDesc + sl.Buffer_NumElements, 1);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{src}, {kDesc}, {descriptor}});
    };
    write_view(cpu + kDeferredSlot * u64{increment}, kDeferredElement);
    // Descriptor k views element first(k) of the buffer.
    const auto write_views = [&](auto first) {
        for (u32 k = 0; k < kViews; ++k) {
            write_view(cpu + (kSrvBase + k) * u64{increment}, first(k));
        }
    };
    const auto dispatch = [&](bool copy_in, u32 srv_base, u32 groups,
                              u64 expected_resolves) {
        const usize result_bytes = groups * kThreadsPerGroup * sizeof(u32);
        const GuestAddr list = h->list(dev, pso);
        if (copy_in) {
            (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                         {{src}, Harness::wide(0), {upload}, Harness::wide(0),
                          Harness::wide(kViews * 4u)});
            h->transition(list, src, D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps,
                     {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature,
                     {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(gpu)});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{1}, Harness::wide(gpu + srv_base * u64{increment})});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{groups}, {1}, {1}});
        h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                      Harness::wide(result_bytes)});
        h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        namespace fp = ::vitreo::graphics::frame_profile;
        const bool profile_enabled = fp::enabled();
        fp::set_enabled_for_testing(true);
        (void)fp::take();
        h->run(dev, queue, list);
        const auto profile = fp::take();
        fp::set_enabled_for_testing(profile_enabled);
        EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)],
                  expected_resolves);
        return h->read_back(readback, result_bytes);
    };

    write_views([](u32 k) { return u64{k}; });
    std::vector<u8> got = dispatch(true, kSrvBase, 1u, kViews + 1u);
    for (u32 t = 0; t < 64; ++t) {
        const u32 i = (t * 37u + 5u) % kViews;
        u32 v = 0;
        std::memcpy(&v, got.data() + t * 4u, 4);
        EXPECT_EQ(v, 0x10000u + i * 7u) << "thread " << t << " descriptor " << i;
    }

    write_views([](u32 k) { return u64{kViews - 1u - k}; });
    got = dispatch(false, kSrvBase, 1u, kViews);
    for (u32 t = 0; t < 64; ++t) {
        const u32 i = (t * 37u + 5u) % kViews;
        u32 v = 0;
        std::memcpy(&v, got.data() + t * 4u, 4);
        EXPECT_EQ(v, 0x10000u + (kViews - 1u - i) * 7u)
            << "rewritten: thread " << t << " descriptor " << i;
    }

    // Copied in (CopyDescriptorsSimple from a CPU-only heap, the way an
    // engine fills its online heap per draw) after the window exists: the
    // next dispatch reads the copies (Learn, CopyDescriptorsSimple: the
    // destination holds the source descriptors once the call returns).
    const GuestAddr offline =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews, false);
    const u64 offline_cpu = h->cpu_start(offline);
    for (u32 k = 0; k < kViews; ++k) {
        write_view(offline_cpu + k * u64{increment}, (k * 11u + 3u) % kViews);
    }
    (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                 {{kViews}, {cpu + kSrvBase * u64{increment}}, {offline_cpu},
                  {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    got = dispatch(false, kSrvBase, 1u, kViews);
    for (u32 t = 0; t < 64; ++t) {
        const u32 i = (t * 37u + 5u) % kViews;
        u32 v = 0;
        std::memcpy(&v, got.data() + t * 4u, 4);
        EXPECT_EQ(v, 0x10000u + ((i * 11u + 3u) % kViews) * 7u)
            << "copied: thread " << t << " descriptor " << i;
    }

    // Gather two source ranges in reverse order into one destination
    // range. The two lists' range boundaries need not align.
    constexpr GuestAddr dest_starts = kArray + 0x40;
    constexpr GuestAddr source_starts = kArray + 0x60;
    constexpr GuestAddr dest_sizes = kArray + 0x80;
    constexpr GuestAddr source_sizes = kArray + 0x90;
    constexpr u32 half = kViews / 2u;
    h->write_ptr(dest_starts, cpu + kSrvBase * u64{increment});
    h->write_ptr(source_starts, offline_cpu + half * u64{increment});
    h->write_ptr(source_starts + h->ptr_size(), offline_cpu);
    h->w32(dest_sizes, kViews);
    h->w32(source_sizes, half);
    h->w32(source_sizes + sizeof(u32), kViews - half);
    (void)h->com(dev, DeviceSlot::CopyDescriptors,
                 {{1}, {dest_starts}, {dest_sizes}, {2}, {source_starts}, {source_sizes},
                  {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    got = dispatch(false, kSrvBase, 1u, kViews);
    for (u32 t = 0; t < 64; ++t) {
        const u32 i = (t * 37u + 5u) % kViews;
        const u32 source = (i + half) % kViews;
        u32 v = 0;
        std::memcpy(&v, got.data() + t * sizeof(u32), sizeof(u32));
        EXPECT_EQ(v, 0x10000u + ((source * 11u + 3u) % kViews) * 7u)
            << "gathered: thread " << t << " descriptor " << i;
    }

    // Moving the SRV table down one slot makes the pending descriptor
    // reachable. Thread kDeferredThread is the first in this dispatch to
    // load array element zero from the existing shader fixture.
    got = dispatch(false, kDeferredSlot, kDeferredGroups, 1u);
    u32 deferred_word = 0;
    std::memcpy(&deferred_word, got.data() + kDeferredThread * sizeof(u32), sizeof(u32));
    EXPECT_EQ(deferred_word, 0x10000u + kDeferredElement * 7u);

    // Give the same buffer bytes a narrower typed view. Rebase the table on
    // later dispatches so the shader also reads both adjacent heap slots.
    constexpr u32 reformatted_index = 3u * 37u + 5u;
    constexpr u32 gathered_source = (reformatted_index + half) % kViews;
    constexpr u32 source_element = (gathered_source * 11u + 3u) % kViews;
    write_view(offline_cpu, 2u * source_element, DXGI_FORMAT_R16_UINT);
    (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                 {{1}, {cpu + (kSrvBase + reformatted_index) * u64{increment}},
                  {offline_cpu}, {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    for (const u32 base : {kSrvBase, kSrvBase - 1u, kSrvBase + 1u}) {
        SCOPED_TRACE(base);
        got = dispatch(false, base, 1u, base == kSrvBase ? 1u : 0u);
        for (u32 t = 0; t < kThreadsPerGroup; ++t) {
            const u32 i = (t * 37u + 5u) % kViews + base - kSrvBase;
            const u32 source = (i + half) % kViews;
            const u32 original = 0x10000u + ((source * 11u + 3u) % kViews) * 7u;
            const u32 expected = i == reformatted_index ? original & 0xFFFFu : original;
            u32 value = 0;
            std::memcpy(&value, got.data() + t * sizeof(value), sizeof(value));
            EXPECT_EQ(value, expected) << "descriptor " << i;
        }
    }

    namespace gfx = ::vitreo::graphics;
    auto& frontend = h->manager->frontend();
    u32 heap_slot = 0;
    const auto* heap_record = frontend.gpu_descriptor(gpu, heap_slot);
    ASSERT_NE(heap_record, nullptr);
    ASSERT_TRUE(heap_record->window);
    const auto& mirror = *heap_record->window;
    ASSERT_FALSE(mirror.aux);
    ASSERT_FALSE(mirror.uint_alias);
    const auto side = [&](u32 slot) {
        return mirror.side_words + static_cast<usize>(slot) * gfx::kDescriptorHeapWindowSideWords;
    };

    // This slot is synchronized but the dispatch never reads it as Buffer<uint>.
    // Two raw views must clear the earlier typed payload and keep it clear.
    constexpr u32 repaired_slot = kSrvBase + kViews - 3u;
    const auto* repaired_side = side(repaired_slot);
    ASSERT_NE(repaired_side[gfx::kDescriptorHeapWindowEntryWord] & gfx::kTypedBufferRaw, 0u);
    ASSERT_TRUE(std::any_of(repaired_side + 1, repaired_side + gfx::kDescriptorHeapWindowNullWord,
                            [](u32 word) { return word != 0u; }));
    for (const u32 count : {4u, 8u}) {
        SCOPED_TRACE(count);
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_TYPELESS);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w64(kDesc + sl.Buffer_FirstElement, count);
        h->w32(kDesc + sl.Buffer_NumElements, count);
        h->w32(kDesc + sl.Buffer_Flags, D3D12_BUFFER_SRV_FLAG_RAW);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{src}, {kDesc}, {offline_cpu}});
        (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                     {{1}, {cpu + repaired_slot * u64{increment}}, {offline_cpu},
                      {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
        EXPECT_EQ(dispatch(false, kSrvBase + 1u, 1u, 1u), got);
        EXPECT_EQ(repaired_side[gfx::kDescriptorHeapWindowEntryWord], count);
        for (u32 word = 1; word < gfx::kDescriptorHeapWindowSideWords; ++word) {
            EXPECT_EQ(repaired_side[word], 0u) << "side word " << word;
        }
    }

    // A batch copy into the bound heap marks the A8 views it wrote, and only
    // those (a (0,0,0,1) border needs the shader blend through them).
    const GuestAddr a8 = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, DXGI_FORMAT_A8_UNORM, 0);
    ASSERT_NE(a8, 0u);
    ASSERT_FALSE(heap_record->misplaces_alpha_in(0, kViews + kSrvBase));
    (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                 {{a8}, {0}, {offline_cpu + 1u * u64{increment}}});
    const u64 last_two = kSrvBase + kViews - 2u;
    (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                 {{2}, {cpu + last_two * increment}, {offline_cpu},
                  {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    EXPECT_TRUE(heap_record->misplaces_alpha_in(last_two + 1u, 1));
    EXPECT_FALSE(heap_record->misplaces_alpha_in(0, last_two + 1u));
    write_view(offline_cpu + 1u * u64{increment}, 0);
    (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                 {{2}, {cpu + last_two * increment}, {offline_cpu},
                  {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    EXPECT_FALSE(heap_record->misplaces_alpha_in(0, kViews + kSrvBase));

    if (!gfx::MetalDevice::instance().supports_tiled_resources()) return;
    // The last two SRVs are in shader reach for mirror synchronization,
    // but the original 64 shader indices never select them.
    constexpr u32 replaced_slots = 2;
    constexpr u32 replaced_first = kSrvBase + kViews - replaced_slots;
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc2, rd.size);
    h->w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
    h->w64(kDesc2 + rd.Width, D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES);
    h->w32(kDesc2 + rd.Height, 1);
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
    h->w32(kDesc2 + rd.SampleDesc_Count, 1);
    h->w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    const GuestAddr tiled = h->made(h->com(dev, DeviceSlot::CreateReservedResource,
        {{kDesc2}, {D3D12_RESOURCE_STATE_COMMON}, {0}, {h->iid(IID_ID3D12RESOURCE)}, {kOut}}));
    ASSERT_NE(tiled, 0u);
    h->zero(kDesc, sl.size);
    h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_UINT);
    h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
    h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    h->w32(kDesc + sl.Buffer_NumElements, 8);
    for (u32 i = 0; i < replaced_slots; ++i) {
        h->w64(kDesc + sl.Buffer_FirstElement, i + 1u);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{tiled}, {kDesc}, {cpu + (replaced_first + i) * u64{increment}}});
    }
    const auto before_replacement = dispatch(false, kSrvBase, 1u, replaced_slots);
    std::array<u32, replaced_slots> previous_ids{};
    for (u32 i = 0; i < replaced_slots; ++i) {
        const u32 slot = replaced_first + i;
        EXPECT_NE(side(slot)[gfx::kDescriptorHeapWindowEntryWord] & gfx::kTypedBufferRaw, 0u);
        const u32 id = mirror.residency_id[slot];
        ASSERT_GT(id, 0u);
        ASSERT_LE(id, mirror.residency_slot.size());
        EXPECT_EQ(side(slot)[gfx::kDescriptorHeapWindowResidencyWord], id);
        EXPECT_EQ(mirror.residency_slot[id - 1], slot);
        previous_ids[i] = id;
    }

    const GuestAddr ordinary = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    ASSERT_NE(ordinary, 0u);
    for (u32 i = 0; i < replaced_slots; ++i) {
        const u64 handle = offline_cpu + i * u64{increment};
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{ordinary}, {0}, {handle}});
        const auto* descriptor = frontend.cpu_descriptor(handle);
        ASSERT_NE(descriptor, nullptr);
        EXPECT_EQ(static_cast<bool>(descriptor->prepared_texture),
                  switches::d3d12::d3d12_prepared_texture_srvs.enabled());
    }
    (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                 {{replaced_slots}, {cpu + replaced_first * u64{increment}}, {offline_cpu},
                  {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    EXPECT_EQ(dispatch(false, kSrvBase, 1u, replaced_slots), before_replacement);
    for (u32 i = 0; i < replaced_slots; ++i) {
        SCOPED_TRACE(i);
        const u32 slot = replaced_first + i;
        for (u32 word = 0; word < gfx::kDescriptorHeapWindowSideWords; ++word) {
            EXPECT_EQ(side(slot)[word], 0u) << "side word " << word;
        }
        EXPECT_EQ(mirror.residency_id[slot], 0u);
        EXPECT_EQ(mirror.residency_slot[previous_ids[i] - 1], ~0u);
    }
}

std::vector<u8> literal_root_table_shader(std::optional<u32> strided_input = {},
                                          bool overwrite = false);

// The replay cost of a heap window's dirty-slot resolves, the way an engine
// that keeps one large online heap pays it: per draw it copies a material's
// descriptors (textures, typed and raw buffer views, CBVs) from a CPU-only
// heap into a ring of the shader-visible heap, then draws with a shader that
// reads the heap through an unbounded table (so the heap has a window, and
// every written slot is resolved into it). The dispatches read a fixed region
// of typed views; the ring is never read, only resolved.
// VITREO_D3D12_WINDOW_BENCH=<frames> reports replay, resource API, dirty
// snapshot and resolve, dispatch upload and Metal assembly times, including the Metal
// time to publish descriptors, construct commands, and record to the queue.
// Publication also reports transient slab acquisition and copy, resource
// retention, and remaining publication work. Dispatch upload bytes are
// broken down by the metadata or constants written into the upload ring.
// Dirty resolve reports scalar and batched residency updates and the rest
// of binding time. Each residency timer includes the actual Metal update.
// VITREO_D3D12_WINDOW_BENCH_TEXTURE_ONLY=1 copies only texture
// SRVs. VITREO_D3D12_WINDOW_BENCH_REUSE=1 resubmits one closed list per
// workload. Without a frame count, one small frame checks the reads.
// VITREO_D3D12_WINDOW_BENCH_LITERAL=1 reads only two fixed SRV indices while
// continuing to copy the same material descriptors outside those indices.
// VITREO_D3D12_WINDOW_BENCH_STRIDED=1 computes the second SRV index on the GPU
// with a multiply-add whose result is always 1 modulo 4.
// VITREO_D3D12_WINDOW_BENCH_REPEAT_COPIES=1 rewrites the same destinations
// with the same source descriptors on every submission.
// VITREO_D3D12_WINDOW_BENCH_PARALLEL=1 divides the dispatches among four
// closed lists sharing the shader-visible heap, each with its own output.
TEST_P(D3D12MetalTest, WindowResolveBench) {
    const char* frames_env = std::getenv("VITREO_D3D12_WINDOW_BENCH");
    const char* textures_env = std::getenv("VITREO_D3D12_WINDOW_BENCH_TEXTURE_ONLY");
    const bool texture_only = textures_env != nullptr && std::atoi(textures_env) != 0;
    const char* reuse_env = std::getenv("VITREO_D3D12_WINDOW_BENCH_REUSE");
    const bool reuse_list = reuse_env != nullptr && std::atoi(reuse_env) != 0;
    const char* literal_env = std::getenv("VITREO_D3D12_WINDOW_BENCH_LITERAL");
    const bool literal_indices = literal_env != nullptr && std::atoi(literal_env) != 0;
    const char* strided_env = std::getenv("VITREO_D3D12_WINDOW_BENCH_STRIDED");
    const bool strided = strided_env != nullptr && std::atoi(strided_env) != 0;
    const bool two_loads = literal_indices || strided;
    const char* repeat_env = std::getenv("VITREO_D3D12_WINDOW_BENCH_REPEAT_COPIES");
    const bool repeat_copies = repeat_env != nullptr && std::atoi(repeat_env) != 0;
    const bool parallel = std::getenv("VITREO_D3D12_WINDOW_BENCH_PARALLEL") != nullptr;
    const u32 list_count = parallel ? 4u : 1u;
    const usize result_bytes = two_loads ? 2u * sizeof(u32) : 256u;
    const u32 frames = frames_env != nullptr ? static_cast<u32>(std::atoi(frames_env)) : 0u;
    const u32 draws = frames != 0 ? 3000u : 8u;
    constexpr u32 kViews = 3000;
    constexpr u32 kCopies = 15;
    constexpr u32 kTextures = 128;
    const u32 typed_count = texture_only ? 0u : 128u;
    const u32 raw_count = texture_only ? 0u : 128u;
    const u32 cbv_count = texture_only ? 0u : 64u;
    const u32 offline_count = kTextures + typed_count + raw_count + cbv_count;
    const u32 ring = draws * kCopies * 4u;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter uav_table;
    uav_table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav_table.ranges.push_back(uav);
    RootParameter srv_table;
    srv_table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = 0xFFFFFFFFu;
    srv_table.ranges.push_back(srv);
    rs.parameters = {uav_table, srv_table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    const auto small_shader = two_loads ? literal_root_table_shader(
        strided ? std::optional<u32>{0x10000u + 7u} : std::nullopt) : std::vector<u8>{};
    const std::span<const u8> shader = two_loads ? std::span<const u8>(small_shader)
                                               : std::span<const u8>(binding_cs_big);
    ASSERT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, kViews * 4u);
    const GuestAddr src = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_COPY_DEST, kViews * 4u);
    std::vector<GuestAddr> outputs, readbacks;
    for (u32 i = 0; i < list_count; ++i) {
        outputs.push_back(h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, result_bytes,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        readbacks.push_back(h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST, result_bytes));
    }
    const GuestAddr material = texture_only ? 0 : h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COMMON, 1u << 20);
    std::vector<GuestAddr> textures;
    for (u32 k = 0; k < kTextures; ++k) {
        textures.push_back(h->resource(dev, D3D12_HEAP_TYPE_DEFAULT,
                                       D3D12_RESOURCE_STATE_COMMON,
                                       D3D12_RESOURCE_DIMENSION_TEXTURE2D, 16, 16,
                                       DXGI_FORMAT_R8G8B8A8_UNORM, 0));
    }
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 i = 0; i < kViews; ++i) h->w32(mapped + i * 4u, 0x10000u + i * 7u);

    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                   list_count + kViews + ring, true);
    const GuestAddr offline =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, offline_count, false);
    const u32 inc = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    const u64 cpu = h->cpu_start(heap);
    const u64 gpu = h->gpu_start(heap);
    const u64 off = h->cpu_start(offline);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, static_cast<u32>(result_bytes / sizeof(u32)));
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    const auto output_slot = [&](u32 index) { return index == 0 ? 0u : kViews + ring + index; };
    for (u32 i = 0; i < list_count; ++i) {
        (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                     {{outputs[i]}, {0}, {kDesc}, {cpu + output_slot(i) * u64{inc}}});
    }
    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    const auto typed_srv = [&](GuestAddr resource, u64 first, u64 dest) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_UINT);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w64(kDesc + sl.Buffer_FirstElement, first);
        h->w32(kDesc + sl.Buffer_NumElements, 1);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{resource}, {kDesc}, {dest}});
    };
    for (u32 k = 0; k < kViews; ++k) typed_srv(src, k, cpu + (1u + k) * u64{inc});
    // The material descriptors.
    u32 o = 0;
    for (u32 k = 0; k < kTextures; ++k, ++o) {
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{textures[k]}, {0}, {off + o * u64{inc}}});
    }
    for (u32 k = 0; k < typed_count; ++k, ++o) {
        typed_srv(material, k * 64u, off + o * u64{inc});
    }
    for (u32 k = 0; k < raw_count; ++k, ++o) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_TYPELESS);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w64(kDesc + sl.Buffer_FirstElement, k * 256u);
        h->w32(kDesc + sl.Buffer_NumElements, 256);
        h->w32(kDesc + sl.Buffer_Flags, D3D12_BUFFER_SRV_FLAG_RAW);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{material}, {kDesc}, {off + o * u64{inc}}});
    }
    const auto& cv = layout::D3D12_CONSTANT_BUFFER_VIEW_DESC[GetParam()];
    const u64 material_va = material != 0 ? h->gpu_va(material) : 0;
    for (u32 k = 0; k < cbv_count; ++k, ++o) {
        h->zero(kDesc, cv.size);
        h->w64(kDesc + cv.BufferLocation, material_va + k * 256u);
        h->w32(kDesc + cv.SizeInBytes, 256);
        (void)h->com(dev, DeviceSlot::CreateConstantBufferView, {{kDesc}, {off + o * u64{inc}}});
    }

    u32 cursor = 0;
    const auto copy_descriptors = [&](u32 copies) {
        if (copies == 0) return;
        if (repeat_copies) cursor = 0;
        for (u32 d = 0; d < draws; ++d) {
            const u32 source = (d * 7u) % (offline_count - copies);
            (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                         {{copies}, {cpu + (1u + kViews + cursor) * u64{inc}},
                          {off + source * u64{inc}},
                          {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
            cursor = (cursor + copies) % (ring - copies);
        }
    };
    u64 close_ns = 0;
    const auto record = [&](bool copy_in, u32 index = 0) {
        const GuestAddr out = outputs[index];
        const GuestAddr list = h->list(dev, pso);
        if (copy_in) {
            (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                         {{src}, Harness::wide(0), {upload}, Harness::wide(0),
                          Harness::wide(kViews * 4u)});
            h->transition(list, src, D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(gpu + output_slot(index) * u64{inc})});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{1}, Harness::wide(gpu + inc)});
        for (u32 d = 0; d < draws / list_count; ++d) {
            (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        }
        h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readbacks[index]}, Harness::wide(0), {out}, Harness::wide(0),
                      Harness::wide(result_bytes)});
        h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const u64 start = ::vitreo::graphics::frame_profile::now_ns();
        EXPECT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        close_ns += ::vitreo::graphics::frame_profile::now_ns() - start;
        return list;
    };
    const auto check = [&](const std::vector<u8>& got, bool rewritten = false) {
        if (two_loads) {
            const std::array<u32, 2> expected{
                0x10000u + 1u * 7u, 0x10000u + (rewritten ? 6u : 5u) * 7u};
            std::array<u32, 2> actual{};
            std::memcpy(actual.data(), got.data(), sizeof(actual));
            EXPECT_EQ(actual, expected);
            return;
        }
        for (u32 t = 0; t < 64; ++t) {
            const u32 i = (t * 37u + 5u) % kViews;
            u32 v = 0;
            std::memcpy(&v, got.data() + t * 4u, 4);
            const u32 element = rewritten && i == 5 ? 6u : i;
            EXPECT_EQ(v, 0x10000u + element * 7u) << "thread " << t;
        }
    };
    const GuestAddr first = record(true);
    copy_descriptors(kCopies);
    h->run_closed(dev, queue, first);
    check(h->read_back(readbacks[0], result_bytes));
    const auto record_lists = [&] {
        std::vector<GuestAddr> lists;
        for (u32 i = 0; i < list_count; ++i) lists.push_back(record(false, i));
        return lists;
    };
    const auto submit = [&](const std::vector<GuestAddr>& lists) {
        if (!parallel) {
            h->run_closed(dev, queue, lists[0]);
            return;
        }
        auto& frontend = h->manager->frontend();
        const u64 before = frontend.m_parallel_replay_lists.load();
        for (u32 i = 0; i < list_count; ++i) h->write_ptr(kArray + i * h->ptr_size(), lists[i]);
        (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{list_count}, {kArray}});
        const GuestAddr fence = h->made(h->com(dev, DeviceSlot::CreateFence,
            {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
        ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, Harness::wide(1)}), S_OK);
        ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion, {Harness::wide(1), {0}}), S_OK);
        if (frames != 0 && switches::d3d12::d3d12_parallel_replay.enabled() &&
            !switches::d3d12::d3d12_direct.enabled()) {
            EXPECT_EQ(frontend.m_parallel_replay_lists.load() - before, list_count);
        }
    };
    if (parallel) {
        const auto lists = record_lists();
        submit(lists);
        for (const auto buffer : readbacks) check(h->read_back(buffer, result_bytes));
        const bool published = frames != 0 && switches::d3d12::d3d12_atomic_window_replay.enabled() &&
            switches::d3d12::d3d12_parallel_replay.enabled() && !switches::d3d12::d3d12_direct.enabled();
        const auto* descriptors = h->manager->frontend().find<DescriptorHeap>(heap, Kind::DescriptorHeap);
        ASSERT_NE(descriptors, nullptr);
        const u64 before = descriptors->published_window.sequence.load();
        if (published) {
            EXPECT_NE(descriptors->published_window.table.load(), nullptr);
            submit(lists);
            EXPECT_EQ(descriptors->published_window.sequence.load(), before);
        }
        typed_srv(src, 6, cpu + 6u * inc);
        submit(lists);
        for (const auto buffer : readbacks) check(h->read_back(buffer, result_bytes), true);
        if (published) EXPECT_GT(descriptors->published_window.sequence.load(), before);
        typed_srv(src, 5, cpu + 6u * inc);
    }
    if (frames == 0) return;
    namespace fp = ::vitreo::graphics::frame_profile;
    fp::set_enabled_for_testing(true);
    for (const u32 copies : {kCopies, 0u}) {
        const auto closed = reuse_list ? record_lists() : std::vector<GuestAddr>{};
        const auto frame = [&] {
            const auto fresh = reuse_list ? std::vector<GuestAddr>{} : record_lists();
            copy_descriptors(copies);
            submit(reuse_list ? closed : fresh);
            return h->read_back(readbacks[0], result_bytes);
        };
        for (u32 w = 0; w < 3; ++w) (void)frame();
        (void)fp::take();
        close_ns = 0;
        const u64 start = fp::now_ns();
        std::vector<u8> output;
        for (u32 f = 0; f < frames; ++f) output = frame();
        const u64 wall = fp::now_ns() - start;
        const fp::Snapshot snap = fp::take();
        check(output);
        for (u32 i = 1; i < list_count; ++i) check(h->read_back(readbacks[i], result_bytes));
        const double replay =
            static_cast<double>(snap.times[static_cast<usize>(fp::Time::Replay)]) / frames;
        const double resource_api =
            static_cast<double>(snap.times[static_cast<usize>(fp::Time::ApiResource)]) / frames;
        // Snapshot begins after the guest heap lock is acquired and mirror
        // setup is complete. Only a nonempty snapshot starts the bind timer.
        const double snapshot =
            static_cast<double>(snap.times[static_cast<usize>(fp::Time::WindowSnapshot)]) / frames;
        const double resolve =
            static_cast<double>(snap.times[static_cast<usize>(fp::Time::WindowResolve)]) / frames;
        const double residency_scalar = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowResidencyScalar)]) / frames;
        const double residency_batch = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowResidencyBatch)]) / frames;
        const double resolve_remainder = std::max(0.0, resolve - residency_scalar - residency_batch);
        const double typed_raw_address = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowTypedRawAddress)]) / frames;
        const double typed_raw_decode = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowTypedRawDecode)]) / frames;
        const double resolve_other = std::max(0.0,
            resolve_remainder - typed_raw_address - typed_raw_decode);
        const double typed_raw_side = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowTypedRawSide)]) / frames;
        const double ordinary_buffer_install = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowOrdinaryBufferInstall)]) / frames;
        const double ordinary_resource_lookup = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowOrdinaryResourceLookup)]) / frames;
        const double cbv_va_resolve = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowCbvVaResolve)]) / frames;
        const double raw_address_resolve = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowRawAddressResolve)]) / frames;
        const double ordinary_side = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowOrdinarySide)]) / frames;
        const double native_slot_clear = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowNativeSlotClear)]) / frames;
        const double bind_view_routing = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowBindViewRouting)]) / frames;
        const double bind_view_resource_lookup = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowBindViewResourceLookup)]) / frames;
        const double prepared_run_build = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowPreparedRunBuild)]) / frames;
        const double prepared_publish = static_cast<double>(
            snap.times[static_cast<usize>(fp::Time::WindowPreparedPublish)]) / frames;
        // The ordinary lookup samples are already included in all-view lookup.
        const double resolve_unattributed = std::max(0.0,
            resolve_other - typed_raw_side - ordinary_buffer_install - bind_view_resource_lookup -
                cbv_va_resolve - raw_address_resolve - ordinary_side - native_slot_clear -
                bind_view_routing - prepared_run_build - prepared_publish);
        const double resolves =
            static_cast<double>(snap.counters[static_cast<usize>(fp::Counter::WindowResolves)]) /
            frames;
        const double prepared_batches = static_cast<double>(
            snap.counters[static_cast<usize>(fp::Counter::WindowPreparedBatches)]) / frames;
        const double recording =
            static_cast<double>(snap.times[static_cast<usize>(fp::Time::ApiRecord)]) / frames;
        const double sealed_dispatches = static_cast<double>(
            snap.counters[static_cast<usize>(fp::Counter::ClosedComputeBindingHits)]) / frames;
        const double window_param_hits = static_cast<double>(
            snap.counters[static_cast<usize>(fp::Counter::WindowParamUploadHits)]) / frames;
        const double dispatch_slab_slices = static_cast<double>(
            snap.counters[static_cast<usize>(fp::Counter::DispatchPublishSlabSlices)]) / frames;
        const auto dispatch_ms = [&](fp::Time time) {
            return static_cast<double>(snap.times[static_cast<usize>(time)]) / frames / 1e6;
        };
        const double dispatch_upload = dispatch_ms(fp::Time::DispatchUpload);
        const double dispatch_assemble = dispatch_ms(fp::Time::DispatchAssemble);
        const double dispatch_publish = dispatch_ms(fp::Time::DispatchPublish);
        const double publish_slab = dispatch_ms(fp::Time::DispatchPublishSlab);
        const double publish_retain = dispatch_ms(fp::Time::DispatchPublishRetain);
        const double publish_remainder = std::max(0.0, dispatch_publish - publish_slab -
                                                        publish_retain);
        const double dispatch_record = dispatch_ms(fp::Time::DispatchRecord);
        const double dispatch_construct = std::max(0.0, dispatch_assemble - dispatch_publish -
                                                        dispatch_record);
        const double dispatches = static_cast<double>(
            snap.counters[static_cast<usize>(fp::Counter::Dispatches)]) / frames;
        const double encoded_dispatches = static_cast<double>(
            snap.counters[static_cast<usize>(fp::Counter::EncodedDispatches)]) / frames;
        const double upload_bytes = static_cast<double>(
            snap.counters[static_cast<usize>(fp::Counter::UploadBytes)]) / frames;
        const double upload_chunks = static_cast<double>(
            snap.counters[static_cast<usize>(fp::Counter::UploadChunks)]) / frames;
        const auto counter_per_frame = [&](fp::Counter counter) {
            return static_cast<double>(snap.counters[static_cast<usize>(counter)]) / frames;
        };
        std::printf("[d3d12-window-bench] copies=%u draws=%u replay=%.3fms/frame "
                    "resolves=%.0f wall=%.3fms/frame material=%s resource-api=%.3fms/frame "
                    "resolve-time=%.3fms/frame snapshot-time=%.3fms/frame prepared-batches=%.0f lists=%s "
                    "record=%.3fms/frame close=%.3fms/frame sealed-dispatches=%.0f "
                    "dispatch-upload=%.3fms/frame dispatch-assemble=%.3fms/frame "
                    "dispatches=%.0f encoded-dispatches=%.0f upload-bytes=%.0f upload-chunks=%.2f "
                    "dispatch-publish=%.3fms/frame dispatch-construct=%.3fms/frame "
                    "dispatch-record=%.3fms/frame dispatch-publish-slab=%.3fms/frame "
                    "dispatch-publish-retain=%.3fms/frame dispatch-publish-remainder=%.3fms/frame "
                    "window-param-hits=%.0f dispatch-slab-slices=%.0f "
                    "upload-window-params-bytes=%.0f upload-view-sizes-bytes=%.0f "
                    "upload-cbv-limits-bytes=%.0f upload-null-flags-bytes=%.0f "
                    "upload-typed-bias-bytes=%.0f upload-root-constants-bytes=%.0f "
                    "upload-sampler-records-bytes=%.0f upload-tiled-residency-bytes=%.0f "
                    "cbv-payload-hits=%.0f residency-scalar-time=%.3fms/frame "
                    "residency-batch-time=%.3fms/frame resolve-remainder=%.3fms/frame "
                    "residency-scalar-calls=%.0f residency-batch-calls=%.0f residency-batch-slots=%.0f "
                    "window-buffer-base-hits=%.0f window-buffer-base-queries=%.0f "
                    "typed-raw-address-time=%.3fms/frame typed-raw-decode-time=%.3fms/frame "
                    "typed-raw-address-calls=%.0f typed-raw-decode-calls=%.0f "
                    "resolve-other-time=%.3fms/frame "
                    "typed-raw-side-time=%.3fms/frame typed-raw-side-writes=%.0f "
                    "ordinary-buffer-install-time=%.3fms/frame ordinary-buffer-install-calls=%.0f "
                    "resolve-unattributed-time=%.3fms/frame window-buffer-word-fast-writes=%.0f "
                    "ordinary-resource-lookup-time=%.3fms/frame ordinary-resource-lookup-calls=%.0f "
                    "cbv-va-resolve-time=%.3fms/frame cbv-va-resolve-calls=%.0f cbv-va-memo-hits=%.0f "
                    "raw-address-resolve-time=%.3fms/frame raw-address-resolve-calls=%.0f "
                    "ordinary-side-time=%.3fms/frame ordinary-side-writes=%.0f "
                    "native-slot-clear-time=%.3fms/frame native-slot-clear-calls=%.0f "
                    "window-typed-buffer-word-fast-writes=%.0f "
                    "bind-view-routing-time=%.3fms/frame bind-view-calls=%.0f "
                    "bind-view-resource-lookup-time=%.3fms/frame bind-view-resource-lookup-calls=%.0f "
                    "prepared-run-build-time=%.3fms/frame prepared-run-build-calls=%.0f "
                    "prepared-run-slots=%.0f prepared-publish-time=%.3fms/frame "
                    "prepared-publish-calls=%.0f prepared-fast-publish-slots=%.0f "
                    "indices=%s literal-table-segments=%.0f\n",
                    copies, draws, replay / 1e6, resolves,
                    static_cast<double>(wall) / 1e6 / frames,
                    texture_only ? "texture" : "mixed", resource_api / 1e6, resolve / 1e6,
                    snapshot / 1e6,
                    prepared_batches, reuse_list ? "reused" : "fresh", recording / 1e6,
                    static_cast<double>(close_ns) / frames / 1e6, sealed_dispatches,
                    dispatch_upload, dispatch_assemble, dispatches, encoded_dispatches,
                    upload_bytes, upload_chunks, dispatch_publish, dispatch_construct,
                    dispatch_record, publish_slab, publish_retain, publish_remainder,
                    window_param_hits, dispatch_slab_slices,
                    counter_per_frame(fp::Counter::DispatchUploadWindowParamsBytes),
                    counter_per_frame(fp::Counter::DispatchUploadViewSizesBytes),
                    counter_per_frame(fp::Counter::DispatchUploadCbvLimitsBytes),
                    counter_per_frame(fp::Counter::DispatchUploadNullFlagsBytes),
                    counter_per_frame(fp::Counter::DispatchUploadTypedBiasBytes),
                    counter_per_frame(fp::Counter::DispatchUploadRootConstantsBytes),
                    counter_per_frame(fp::Counter::DispatchUploadSamplerRecordsBytes),
                    counter_per_frame(fp::Counter::DispatchUploadTiledResidencyBytes),
                    counter_per_frame(fp::Counter::CbvPayloadUploadHits), residency_scalar / 1e6,
                    residency_batch / 1e6, resolve_remainder / 1e6,
                    counter_per_frame(fp::Counter::WindowResidencyScalarCalls),
                    counter_per_frame(fp::Counter::WindowResidencyBatchCalls),
                    counter_per_frame(fp::Counter::WindowResidencyBatchSlots),
                    counter_per_frame(fp::Counter::WindowBufferBaseHits),
                    counter_per_frame(fp::Counter::WindowBufferBaseQueries),
                    typed_raw_address / 1e6, typed_raw_decode / 1e6,
                    counter_per_frame(fp::Counter::WindowTypedRawAddressCalls),
                    counter_per_frame(fp::Counter::WindowTypedRawDecodeCalls), resolve_other / 1e6,
                    typed_raw_side / 1e6, counter_per_frame(fp::Counter::WindowTypedRawSideWrites),
                    ordinary_buffer_install / 1e6,
                    counter_per_frame(fp::Counter::WindowOrdinaryBufferInstallCalls),
                    resolve_unattributed / 1e6,
                    counter_per_frame(fp::Counter::WindowBufferWordFastWrites),
                    ordinary_resource_lookup / 1e6,
                    counter_per_frame(fp::Counter::WindowOrdinaryResourceLookupCalls),
                    cbv_va_resolve / 1e6, counter_per_frame(fp::Counter::WindowCbvVaResolveCalls),
                    counter_per_frame(fp::Counter::WindowCbvVaMemoHits),
                    raw_address_resolve / 1e6,
                    counter_per_frame(fp::Counter::WindowRawAddressResolveCalls),
                    ordinary_side / 1e6, counter_per_frame(fp::Counter::WindowOrdinarySideWrites),
                    native_slot_clear / 1e6,
                    counter_per_frame(fp::Counter::WindowNativeSlotClearCalls),
                    counter_per_frame(fp::Counter::WindowTypedBufferWordFastWrites),
                    bind_view_routing / 1e6, counter_per_frame(fp::Counter::WindowBindViewCalls),
                    bind_view_resource_lookup / 1e6,
                    counter_per_frame(fp::Counter::WindowBindViewResourceLookupCalls),
                    prepared_run_build / 1e6,
                    counter_per_frame(fp::Counter::WindowPreparedRunBuildCalls),
                    counter_per_frame(fp::Counter::WindowPreparedRunSlots),
                    prepared_publish / 1e6,
                    counter_per_frame(fp::Counter::WindowPreparedPublishCalls),
                    counter_per_frame(fp::Counter::WindowPreparedFastPublishSlots),
                    strided ? "strided" : literal_indices ? "literal" : "dynamic",
                    counter_per_frame(fp::Counter::WindowLiteralTableSegments));
    }
    fp::set_enabled_for_testing(false);
}

// SM 6.6 dynamic resources (ResourceDescriptorHeap[i]) as the DXIL lowering
// writes them: an ordinary 5.1 declaration in register space
// graphics::kDxbcResourceHeapSpace, element i = heap slot i. The shader is
// a09's cs_big (fxc) with T0's space DWORD patched to that space and the
// container checksum recomputed -- a hand-made extension-token shader. The
// root signature has only the u0 table and the
// D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED flag; without
// the flag the PSO is refused.
TEST_P(D3D12MetalTest, HeapIndexedSrvsReadTheBoundHeapFromSlotZero) {
    constexpr u32 kViews = 3000;
    // dcl_resource_buffer (uint) T0[0:*], space 0 (cs_big.asm): the 5.1 token
    // run ends with the space DWORD.
    static const u8 kDecl[] = {0x58, 0x08, 0x00, 0x07, 0x46, 0x7e, 0x30, 0x00,
                               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                               0xff, 0xff, 0xff, 0xff, 0x44, 0x44, 0x00, 0x00};
    std::vector<u8> shader(binding_cs_big, binding_cs_big + sizeof(binding_cs_big));
    usize at = 0;
    for (; at + sizeof(kDecl) + 4 <= shader.size(); ++at) {
        if (std::memcmp(shader.data() + at, kDecl, sizeof(kDecl)) == 0) break;
    }
    ASSERT_LT(at + sizeof(kDecl) + 4, shader.size()) << "T0 declaration";
    const u32 space = ::vitreo::graphics::kDxbcResourceHeapSpace;
    std::memcpy(shader.data() + at + sizeof(kDecl), &space, 4);
    ::vitreo::graphics::dxbc_container_checksum(shader.data(),
                                      static_cast<u32>(shader.size()),
                                      shader.data() + 4);
    ASSERT_TRUE(::vitreo::graphics::dxbc_container_verified(shader.data(), shader.size()));

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const auto make_root = [&](u32 flags) {
        RootSignatureDesc rs;
        rs.flags = flags;
        RootParameter uav_table;
        uav_table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        RootDescriptorRange uav;
        uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav.num_descriptors = 1;
        uav_table.ranges.push_back(uav);
        rs.parameters = {uav_table};
        std::vector<u8> blob;
        std::string error;
        EXPECT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob,
                                           error),
                  S_OK)
            << error;
        EXPECT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
        return h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                              {{0}, {kBlob}, {blob.size()},
                               {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    };
    ASSERT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    const auto make_pso = [&](GuestAddr root) {
        h->zero(kDesc, cl.size);
        h->write_ptr(kDesc + cl.pRootSignature, root);
        h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
        h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
        return h->com(dev, DeviceSlot::CreateComputePipelineState,
                      {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}});
    };
    EXPECT_EQ(make_pso(make_root(0)), static_cast<u64>(E_INVALIDARG))
        << "a heap-indexed shader needs CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED";
    const GuestAddr root =
        make_root(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED);
    const GuestAddr pso = h->made(make_pso(root));

    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ,
                                       kViews * 4u);
    const GuestAddr src = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_COPY_DEST, kViews * 4u);
    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 256,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 i = 0; i < kViews; ++i) h->w32(mapped + i * 4u, 0x10000u + i * 7u);

    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews + 1, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    const u64 cpu = h->cpu_start(heap);
    const u64 gpu = h->gpu_start(heap);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 64);
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{out}, {0}, {kDesc}, {cpu}});
    // Heap slot 1 + k views element k.
    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    for (u32 k = 0; k < kViews; ++k) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_UINT);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sl.Shader4ComponentMapping,
               D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w64(kDesc + sl.Buffer_FirstElement, k);
        h->w32(kDesc + sl.Buffer_NumElements, 1);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{src}, {kDesc}, {cpu + (1u + k) * u64{increment}}});
    }
    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{src}, Harness::wide(0), {upload}, Harness::wide(0),
                  Harness::wide(kViews * 4u)});
    h->transition(list, src, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    h->write_ptr(kArray, heap);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{0}, Harness::wide(gpu)});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                  Harness::wide(256)});
    namespace fp = ::vitreo::graphics::frame_profile;
    const bool profile_enabled = fp::enabled();
    fp::set_enabled_for_testing(true);
    (void)fp::take();
    h->run(dev, queue, list);
    const auto profile = fp::take();
    fp::set_enabled_for_testing(profile_enabled);
    EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)], kViews + 1u);
    const std::vector<u8> got = h->read_back(readback, 256);
    for (u32 t = 0; t < 64; ++t) {
        // cs_big reads element (t * 37 + 5) % 3000: heap slot i, which
        // views element i - 1 (slot 0 is the UAV; i is never 0 here).
        const u32 i = (t * 37u + 5u) % kViews;
        u32 v = 0;
        std::memcpy(&v, got.data() + t * 4u, 4);
        EXPECT_EQ(v, 0x10000u + (i - 1u) * 7u) << "thread " << t << " slot " << i;
    }
}

// cs_big's SM 5.1 declarations and scalar loads, with immediate register
// indices 1 and 5 in the unbounded range and one thread storing both words.
std::vector<u8> literal_root_table_shader(std::optional<u32> strided_input, bool overwrite) {
    std::vector<u32> words{
        0x00050051u, 0u,
        0x0100086Au,
        0x07000858u, 0x00307E46u, 0u, 0u, 0xFFFFFFFFu, 0x00004444u, 0u,
        0x0600009Du, 0x0031EE46u, 0u, 0u, 0u, 0u,
        0x02000068u, 1u,
        0x0400009Bu, 1u, 1u, 1u,
        // ld r0.x, l(0, 0, 0, 0), T0[1].xyzw
        0x0B00002Du, 0x00100012u, 0u, 0x00004002u, 0u, 0u, 0u, 0u, 0x00207E46u, 0u, 1u,
        // store_raw U0[0].x, l(0), r0.x
        0x080000A6u, 0x0021E012u, 0u, 0u, 0x00004001u, 0u, 0x0010000Au, 0u,
    };
    if (strided_input) {
        // imad r0.y, r0.x, l(60), l(5 - 60 * input)
        // The first load supplies r0.x at runtime. The arithmetic wraps to 5
        // for this input and every possible result is 1 modulo 4.
        words.insert(words.end(), {0x09000023u, 0x00100022u, 0u, 0x0010000Au, 0u,
                                   0x00004001u, 60u, 0x00004001u,
                                   5u - 60u * *strided_input});
        if (overwrite) {
            // mov r0.y, l(4), replacing the proven residue with another one
            words.insert(words.end(), {0x05000036u, 0x00100022u, 0u, 0x00004001u, 4u});
        }
        // ld r0.x, l(0, 0, 0, 0), T0[r0.y].xyzw
        words.insert(words.end(), {0x0C00002Du, 0x00100012u, 0u, 0x00004002u,
                                   0u, 0u, 0u, 0u, 0x04207E46u, 0u, 0x0010001Au, 0u});
    } else {
        // ld r0.x, l(0, 0, 0, 0), T0[5].xyzw
        words.insert(words.end(), {0x0B00002Du, 0x00100012u, 0u, 0x00004002u,
                                   0u, 0u, 0u, 0u, 0x00207E46u, 0u, 5u});
    }
    words.insert(words.end(), {
        // store_raw U0[0].x, l(4), r0.x
        0x080000A6u, 0x0021E012u, 0u, 0u, 0x00004001u, 4u, 0x0010000Au, 0u,
        0x0100003Eu,
    });
    return compute_dxbc(std::move(words));
}

void D3D12MetalTest::check_literal_heap_indices(bool direct_heap, bool strided, bool overwrite) {
    constexpr u32 kSlots = 8;
    constexpr u32 kSrvBase = 1;
    const u32 output_slot = direct_heap ? 4u : 0u;
    constexpr std::array<u32, kSlots> source_words{11u, 23u, 37u, 53u, 71u, 89u, 109u, 131u};
    constexpr usize kOutputBytes = 2 * sizeof(u32);
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    if (direct_heap) {
        rs.flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    } else {
        RootDescriptorRange srv;
        srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv.num_descriptors = 0xFFFFFFFFu;
        RootParameter srvs;
        srvs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        srvs.ranges = {srv};
        RootDescriptorRange uav;
        uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav.num_descriptors = 1;
        RootParameter uavs;
        uavs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        uavs.ranges = {uav};
        rs.parameters = {srvs, uavs};
    }
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    const auto make_pso = [&](std::span<const u8> shader) {
        EXPECT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
        h->zero(kDesc, cl.size);
        h->write_ptr(kDesc + cl.pRootSignature, root);
        h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
        h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
        return h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
            {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    };
    const GuestAddr pso = direct_heap ? make_pso(binding_cs_literal_heap)
        : make_pso(literal_root_table_shader(
            strided ? std::optional<u32>{source_words[2]} : std::nullopt, overwrite));
    ASSERT_NE(pso, 0u);

    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(source_words));
    const GuestAddr src = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COPY_DEST, sizeof(source_words));
    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kOutputBytes,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, kOutputBytes);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
        reinterpret_cast<const u8*>(source_words.data()), sizeof(source_words)).is_ok());
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});

    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots, true);
    const u64 stride = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                              {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    ASSERT_NE(stride, 0u);
    const u64 cpu = h->cpu_start(heap);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, kOutputBytes / sizeof(u32));
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{out}, {0}, {kDesc}, {cpu + output_slot * stride}});
    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    const auto write_srv = [&](u32 slot, u32 element) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_UINT);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w32(kDesc + sl.Buffer_NumElements, 1);
        h->w64(kDesc + sl.Buffer_FirstElement, element);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{src}, {kDesc}, {cpu + slot * stride}});
    };
    for (u32 slot = 0; slot < kSlots; ++slot) {
        if (slot != output_slot) write_srv(slot, slot);
    }

    const auto record = [&](GuestAddr pipeline, bool copy_in) {
        const GuestAddr list = h->list(dev, pipeline);
        if (copy_in) {
            (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                         {{src}, Harness::wide(0), {upload}, Harness::wide(0),
                          Harness::wide(sizeof(source_words))});
            h->transition(list, src, D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        } else {
            h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        if (!direct_heap) {
            const u64 gpu = h->gpu_start(heap);
            (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                         {{0}, Harness::wide(gpu + kSrvBase * stride)});
            (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                         {{1}, Harness::wide(gpu + output_slot * stride)});
        }
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                      Harness::wide(kOutputBytes)});
        EXPECT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        return list;
    };
    const auto submit = [&](GuestAddr list, u32 resolves) {
        namespace fp = ::vitreo::graphics::frame_profile;
        const bool profile_enabled = fp::enabled();
        fp::set_enabled_for_testing(true);
        (void)fp::take();
        h->run_closed(dev, queue, list);
        const auto profile = fp::take();
        fp::set_enabled_for_testing(profile_enabled);
        EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)], resolves);
        const auto result = h->read_back(readback, kOutputBytes);
        std::array<u32, 2> words{};
        std::memcpy(words.data(), result.data(), kOutputBytes);
        return words;
    };
    const bool restrict_table = switches::d3d12::d3d12_literal_table_window_reach.enabled();
    const GuestAddr first = record(pso, true);
    if (strided && !overwrite) write_srv(6u, 7u);
    const auto words = submit(first, direct_heap || (restrict_table && !overwrite) ? 3u : kSlots);
    EXPECT_EQ(words[0], source_words[2]);
    const usize second_slot = overwrite ? 5u : strided ? 7u : 6u;
    EXPECT_EQ(words[1], source_words[second_slot]);
    if (strided && !overwrite) {
        const GuestAddr broad = make_pso(literal_root_table_shader(source_words[2], true));
        ASSERT_NE(broad, 0u);
        const GuestAddr second = record(broad, false);
        write_srv(5u, 1u);
        const auto after = submit(second, restrict_table ? (kSlots - 3u) : 1u);
        EXPECT_EQ(after[0], source_words[2]);
        EXPECT_EQ(after[1], source_words[1]);
    }
}

// Every slot is dirty, but the shader uses only absolute slots 2, 4 and 6.
TEST_P(D3D12MetalTest, LiteralHeapIndicesResolveOnlyReferencedDescriptors) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    check_literal_heap_indices(true);
}

// The unbounded SRV indices are relative to a nonzero root-table base.
TEST_P(D3D12MetalTest, LiteralUnboundedTableIndicesResolveOnlyReferencedDescriptors) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    check_literal_heap_indices(false);
}

TEST_P(D3D12MetalTest, StridedUnboundedTableDefersUnreachableDescriptors) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    check_literal_heap_indices(false, true);
}

TEST_P(D3D12MetalTest, OverwrittenStridedIndexUsesUnrestrictedReach) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    check_literal_heap_indices(false, true, true);
}

std::vector<u32> runtime_cbv_bound_program(u32 version,
                                           std::initializer_list<u32> declarations,
                                           std::initializer_list<u32> output, bool in_loop = false) {
    // Read X from T0[0], clamp it by cb0[11].y when nonzero, then
    // read T0[19 * min(X, B)]. The low IMUL word wraps at 32 bits.
    std::vector<u32> program{
        version, 0u, 0x0100086Au,
        0x07000858u, 0x00307E46u, 0u, 0u, UINT32_MAX, 0x00004444u, 0u,
        0x07000859u, 0x00308E46u, 0u, 0u, 0u, 12u, 0u,
        0x02000068u, 1u,
    };
    program.insert(program.end(), declarations);
    program.insert(program.end(), {
        0x0B00002Du, 0x00100012u, 0u, 0x00004002u, 0u, 0u, 0u, 0u, 0x00207E46u, 0u, 0u,
        0x0304001Fu, 0x0010000Au, 0u,
        0x09000054u, 0x00100022u, 0u, 0x0010000Au, 0u, 0x00308556u, 0u, 0u, 11u,
        0x01000012u,
        0x05000036u, 0x00100022u, 0u, 0x00004001u, 0u,
        0x01000015u,
        0x08000026u, 0x0000D000u, 0x00100022u, 0u, 0x00100556u, 0u, 0x00004001u, 19u,
    });
    if (in_loop) {
        // Change the index on the loop edge, then read before leaving.
        program.insert(program.end(), {
            0x01000030u,
            0x0700001Eu, 0x00100022u, 0u, 0x00100556u, 0u, 0x00004001u, 1u,
        });
    }
    program.insert(program.end(), {
        0x0C00002Du, 0x00100012u, 0u, 0x00004002u, 0u, 0u, 0u, 0u, 0x04207E46u, 0u, 0x0010001Au, 0u,
    });
    if (in_loop) program.insert(program.end(), {0x01000002u, 0x01000016u});
    program.insert(program.end(), output);
    program.push_back(0x0100003Eu);
    program[1] = static_cast<u32>(program.size());
    return program;
}

TEST_P(D3D12MetalTest, RuntimeCbvBoundDefersUnreachableDescriptors) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    const auto make_shader = [](bool in_loop) {
        return compute_dxbc(runtime_cbv_bound_program(0x00050051u,
            {0x0600009Du, 0x0031EE46u, 0u, 0u, 0u, 0u, 0x0400009Bu, 1u, 1u, 1u},
            {0x080000A6u, 0x0021E012u, 0u, 0u, 0x00004001u, 0u, 0x0010000Au, 0u}, in_loop));
    };
    constexpr u32 kBase = 4;
    constexpr u32 kBoundWord = 11u * 4u + 1u;
    constexpr u32 kOverflow = 226050911;
    constexpr u32 kSourceBytes = 256;
    constexpr std::array<u32, 7> values{3u, 123u, 456u, 789u, 0u, kOverflow, 1011u};
    const bool enabled = switches::d3d12::d3d12_runtime_table_window_reach.enabled();
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr source = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, kSourceBytes);
    ASSERT_EQ(h->com(source, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    ASSERT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2),
        reinterpret_cast<const u8*>(values.data()), sizeof(values)).is_ok());
    (void)h->com(source, ResourceSlot::Unmap, {{0}, {0}});
    const GuestAddr constants = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, 512);
    ASSERT_EQ(h->com(constants, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, 4u);
    const u64 stride = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                              {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    ASSERT_NE(stride, 0u);
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    const char* bench_env = std::getenv("VITREO_D3D12_RUNTIME_REACH_BENCH");
    const u32 bench_frames = bench_env ? static_cast<u32>(std::clamp(std::atoi(bench_env), 0, 120)) : 0u;
    constexpr u32 kTailBegin = 128;
    const char* tail_env = std::getenv("VITREO_D3D12_RUNTIME_REACH_BENCH_SLOTS");
    const u32 tail_slots = tail_env ? static_cast<u32>(std::clamp(std::atoi(tail_env), 1, 100000))
                                   : 45000u;
    const bool sparse_bench = std::getenv("VITREO_D3D12_RUNTIME_REACH_BENCH_SPARSE") != nullptr;
    enum class Source {
        TableVolatile, RootVolatile, Constants, RootWhileSet, RootStatic, RootLegacy, RootLoop
    };
    for (const auto mode : {Source::TableVolatile, Source::RootVolatile, Source::Constants,
                           Source::RootWhileSet, Source::RootStatic, Source::RootLegacy,
                           Source::RootLoop}) {
        SCOPED_TRACE(static_cast<int>(mode));
        RootSignatureDesc desc;
        desc.version = mode == Source::RootLegacy ? ROOT_SIGNATURE_VERSION_1_0
                                                  : ROOT_SIGNATURE_VERSION_1_1;
        RootDescriptorRange srv;
        srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv.num_descriptors = UINT32_MAX;
        srv.flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
        RootDescriptorRange uav;
        uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav.num_descriptors = 1;
        RootParameter srvs;
        srvs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        srvs.ranges = {srv};
        RootParameter uavs = srvs;
        uavs.ranges = {uav};
        RootParameter bound;
        if (mode == Source::Constants) {
            bound.parameter_type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            bound.num_32bit_values = 48u;
        } else if (mode != Source::TableVolatile) {
            bound.parameter_type = D3D12_ROOT_PARAMETER_TYPE_CBV;
            if (mode == Source::RootVolatile || mode == Source::RootLoop)
                bound.flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
            if (mode == Source::RootStatic) bound.flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC;
        } else {
            RootDescriptorRange cbv;
            cbv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
            cbv.num_descriptors = 1;
            cbv.flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
                        D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
            bound.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            bound.ranges = {cbv};
        }
        if (mode == Source::RootLegacy) srvs.ranges[0].flags = 0;
        desc.parameters = {srvs, uavs, bound};
        std::vector<u8> blob;
        std::string error;
        ASSERT_EQ(serialize_root_signature(desc, desc.version, blob, error), S_OK) << error;
        ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
        const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
            {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
        const auto shader = make_shader(mode == Source::RootLoop);
        ASSERT_TRUE(h->memory.write_bytes(kShader, shader.data(), shader.size()).is_ok());
        h->zero(kDesc, cl.size);
        h->write_ptr(kDesc + cl.pRootSignature, root);
        h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
        h->write_ptr(kDesc + cl.CS_BytecodeLength, shader.size());
        const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
            {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
        ASSERT_NE(pso, 0u);
        const bool benchmark = bench_frames != 0 && mode == Source::RootVolatile;
        const bool sparse = benchmark && sparse_bench;
        if (sparse) ASSERT_GT(tail_slots, 31000u);
        const u32 dispatches = sparse ? 1500u : 1u;
        const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                     benchmark ? kTailBegin + tail_slots : 96u, true);
        const u64 cpu = h->cpu_start(heap);
        const u64 gpu = h->gpu_start(heap);
        const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
        h->zero(kDesc, ul.size);
        h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
        h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
        h->w32(kDesc + ul.Buffer_NumElements, 1u);
        h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
        (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView, {{out}, {0}, {kDesc}, {cpu}});
        const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
        const auto write_srv = [&](u64 handle, u32 element) {
            h->zero(kDesc, sl.size);
            h->w32(kDesc + sl.Format, DXGI_FORMAT_R32_UINT);
            h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
            h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
            h->w32(kDesc + sl.Buffer_NumElements, 1);
            h->w64(kDesc + sl.Buffer_FirstElement, element);
            (void)h->com(dev, DeviceSlot::CreateShaderResourceView, {{source}, {kDesc}, {handle}});
        };
        const auto srv_at = [&](u32 offset, u32 element) {
            write_srv(cpu + (kBase + offset) * stride, element);
        };
        const auto cbv_at = [&](u32 offset) {
            const auto& cv = layout::D3D12_CONSTANT_BUFFER_VIEW_DESC[GetParam()];
            h->zero(kDesc, cv.size);
            h->w64(kDesc + cv.BufferLocation, h->gpu_va(constants) + offset);
            h->w32(kDesc + cv.SizeInBytes, 256u);
            (void)h->com(dev, DeviceSlot::CreateConstantBufferView, {{kDesc}, {cpu + stride}});
        };
        srv_at(0u, 0u);
        srv_at(13u, 6u);
        srv_at(19u, 1u);
        srv_at(57u, 2u);
        if (mode == Source::RootLoop) {
            srv_at(20u, 1u);
            srv_at(58u, 2u);
        }
        srv_at(80u, 3u);
        if (mode == Source::TableVolatile) cbv_at(0u);
        if (mode == Source::RootStatic) h->w32(mapped + kBoundWord * sizeof(u32), 1u);

        const GuestAddr list = h->list(dev, pso);
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(gpu + kBase * stride)});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{1}, Harness::wide(gpu)});
        if (mode == Source::Constants) {
            (void)h->com(list, GraphicsCommandListSlot::SetComputeRoot32BitConstant,
                         {{2}, {1}, {kBoundWord}});
        } else if (mode != Source::TableVolatile) {
            (void)h->com(list, GraphicsCommandListSlot::SetComputeRootConstantBufferView,
                         {{2}, Harness::wide(h->gpu_va(constants))});
        } else {
            (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                         {{2}, Harness::wide(gpu + stride)});
        }
        for (u32 dispatch = 0; dispatch < dispatches; ++dispatch) {
            (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        }
        h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {out}, Harness::wide(0), Harness::wide(4)});
        h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        const bool bounded = enabled && mode != Source::RootWhileSet &&
                             mode != Source::TableVolatile && mode != Source::RootLoop;
        const auto submit = [&](u32 expected, bool proof) {
            namespace fp = ::vitreo::graphics::frame_profile;
            const bool was_enabled = fp::enabled();
            fp::set_enabled_for_testing(true);
            (void)fp::take();
            h->run_closed(dev, queue, list);
            std::array<char, 2048> reasons{};
            fp::format_reasons(reasons.data(), reasons.size());
            const auto profile = fp::take();
            fp::set_enabled_for_testing(was_enabled);
            const auto bytes = h->read_back(readback, 4u);
            u32 result = 0;
            std::memcpy(&result, bytes.data(), sizeof(result));
            EXPECT_EQ(result, expected);
            const std::string reason = "window-runtime-table-bound=" + std::to_string(dispatches) + ".0";
            EXPECT_EQ(std::string_view(reasons.data()).find(reason) !=
                      std::string_view::npos, proof);
            return profile.counters[static_cast<usize>(fp::Counter::WindowResolves)];
        };
        if (mode != Source::RootStatic) h->w32(mapped + kBoundWord * sizeof(u32), 1u);
        const u64 first = submit(values[1], bounded);
        if (mode == Source::Constants || mode == Source::RootStatic) continue;
        if (mode == Source::TableVolatile) {
            h->w32(mapped + 256u + kBoundWord * sizeof(u32), 3u);
            cbv_at(256u);
        } else {
            h->w32(mapped + kBoundWord * sizeof(u32), 3u);
        }
        const u64 second = submit(values[2], bounded);
        EXPECT_EQ(second, bounded || mode == Source::TableVolatile ? 1u : 0u);
        EXPECT_EQ(submit(values[2], bounded), 0u);
        if (mode != Source::RootVolatile) continue;
        h->w32(mapped + kBoundWord * sizeof(u32), 1u);
        srv_at(19u, 3u);
        EXPECT_EQ(submit(values[3], bounded), 1u);
        // Wrap must abandon the runtime prefix and read relative slot 13.
        h->w32(mapped + kBoundWord * sizeof(u32), kOverflow);
        srv_at(0u, 5u);
        EXPECT_EQ(submit(values[6], false), bounded ? 2u : 1u);
        EXPECT_GE(first, bounded ? 3u : 5u);
        // Nonzero bound and zero X still execute the alternate branch.
        h->w32(mapped + kBoundWord * sizeof(u32), 3u);
        srv_at(0u, 4u);
        EXPECT_EQ(submit(0u, bounded), 1u);
        if (!benchmark) continue;

        u64 staging_cpu = 0;
        if (!sparse) {
            const GuestAddr staging = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                              2u * tail_slots, false);
            staging_cpu = h->cpu_start(staging);
            for (u32 i = 0; i < 2u * tail_slots; ++i) {
                write_srv(staging_cpu + stride * i, 1u + i / tail_slots);
            }
        } else {
            // B=1600 gives a 30,401-element prefix, with X still selecting
            // relative slot 57. One changed slot lands inside that prefix.
            h->w32(mapped + kBoundWord * sizeof(u32), 1600u);
        }
        srv_at(0u, 0u);
        (void)submit(values[2], bounded);
        namespace fp = ::vitreo::graphics::frame_profile;
        u64 replay_ns = 0, resolve_ns = 0, snapshot_ns = 0, slots = 0;
        for (u32 frame = 0; frame < bench_frames; ++frame) {
            if (sparse) {
                const u32 value = 1u + (frame & 1u);
                srv_at(30400u, value);
                srv_at(kTailBegin + tail_slots - kBase - 1u, value);
            } else {
                (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                    {{tail_slots}, {cpu + stride * kTailBegin},
                     {staging_cpu + stride * tail_slots * (frame & 1u)},
                     {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
            }
            fp::set_enabled_for_testing(true);
            (void)fp::take();
            h->run_closed(dev, queue, list);
            const auto sample = fp::take();
            fp::set_enabled_for_testing(false);
            replay_ns += sample.times[static_cast<usize>(fp::Time::Replay)];
            resolve_ns += sample.times[static_cast<usize>(fp::Time::WindowResolve)];
            snapshot_ns += sample.times[static_cast<usize>(fp::Time::WindowSnapshot)];
            slots += sample.counters[static_cast<usize>(fp::Counter::WindowResolves)];
        }
        const auto last = h->read_back(readback, sizeof(u32));
        u32 final_value = 0;
        std::memcpy(&final_value, last.data(), sizeof(final_value));
        EXPECT_EQ(final_value, values[2]);
        const u32 per_frame = sparse ? (bounded ? 1u : 2u) : (bounded ? 0u : tail_slots);
        EXPECT_EQ(slots, u64{per_frame} * bench_frames);
        std::array<char, 4096> ignored_reasons{};
        fp::format_reasons(ignored_reasons.data(), ignored_reasons.size());
        const double denom = 1e6 * bench_frames;
        std::printf("[d3d12-runtime-reach-bench] enabled=%d sparse=%d frames=%u dirty=%llu replay=%.3f snapshot=%.3f resolve=%.3f\n",
                    bounded, sparse, bench_frames, static_cast<unsigned long long>(slots),
                    replay_ns / denom, snapshot_ns / denom, resolve_ns / denom);
    }
}

TEST_P(D3D12MetalTest, RuntimeCbvBoundUsesStageVisibleRootArguments) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kInputName = kData + 0x17000;
    constexpr GuestAddr kInput = kData + 0x17020;
    constexpr GuestAddr kVb = kData + 0x17060;
    constexpr GuestAddr kView = kData + 0x17080;
    constexpr GuestAddr kRect = kData + 0x170C0;
    constexpr GuestAddr kRtv = kData + 0x170E0;
    constexpr u32 kFormat = DXGI_FORMAT_R32G32B32A32_UINT;
    constexpr u32 kBoundByte = (11u * 4u + 1u) * sizeof(u32);
    constexpr u32 kExtent = 4;
    constexpr u32 kPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc desc;
    desc.version = ROOT_SIGNATURE_VERSION_1_1;
    desc.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = UINT32_MAX;
    srv.flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.ranges = {srv};
    RootParameter vertex;
    vertex.parameter_type = D3D12_ROOT_PARAMETER_TYPE_CBV;
    vertex.shader_visibility = D3D12_SHADER_VISIBILITY_VERTEX;
    vertex.flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
    RootParameter pixel = vertex;
    pixel.shader_visibility = D3D12_SHADER_VISIBILITY_PIXEL;
    desc.parameters = {table, vertex, pixel};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(desc, desc.version, blob, error), S_OK) << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    const auto vs = so_dxbc(runtime_cbv_bound_program(0x00010051u,
        {0x0300005Fu, 0x001010F2u, 0u, 0x04000067u, 0x001020F2u, 0u, 1u,
         0x03000065u, 0x00102012u, 1u},
        {0x05000036u, 0x001020F2u, 0u, 0x00101E46u, 0u,
         0x05000056u, 0x00102012u, 1u, 0x0010000Au, 0u}),
        {{"POSITION", 0, 0, 3, 0, 0xf}},
        {{"SV_Position", 0, 1, 3, 0, 0xf}, {"BOUND_VALUE", 0, 0, 3, 1, 0x1}});
    const auto ps = so_dxbc(runtime_cbv_bound_program(0x00000051u,
        {0x03000862u, 0x00101012u, 1u, 0x03000065u, 0x001020F2u, 0u},
        {0x08000036u, 0x001020F2u, 0u, 0x00004002u, 0u, 0u, 17u, 23u,
         0x0500001Cu, 0x00102012u, 0u, 0x0010100Au, 1u,
         0x05000036u, 0x00102022u, 0u, 0x0010000Au, 0u}),
        {{"BOUND_VALUE", 0, 0, 3, 1, 0x1}},
        {{"SV_Target", 0, 0, 1, 0, 0xf}});
    ASSERT_TRUE(h->memory.write_bytes(kShader, vs.data(), vs.size()).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPs, ps.data(), ps.size()).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kInputName, reinterpret_cast<const u8*>("POSITION"), 9).is_ok());
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    h->zero(kInput, il.size);
    h->write_ptr(kInput + il.SemanticName, kInputName);
    h->w32(kInput + il.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& bt = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + gl.VS_BytecodeLength, vs.size());
    h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
    h->write_ptr(kDesc + gl.PS_BytecodeLength, ps.size());
    h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kInput);
    h->w32(kDesc + gl.InputLayout_NumElements, 1u);
    h->w32(kDesc + gl.BlendState_RenderTarget + bt.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, UINT32_MAX);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1u);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    h->w32(kDesc + gl.NumRenderTargets, 1u);
    h->w32(kDesc + gl.RTVFormats, kFormat);
    h->w32(kDesc + gl.SampleDesc_Count, 1u);
    const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
        {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(pso, 0u);

    const auto upload = [&](std::span<const u8> bytes) {
        const auto buffer = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, bytes.size());
        EXPECT_EQ(h->com(buffer, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        EXPECT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2), bytes.data(), bytes.size()).is_ok());
        (void)h->com(buffer, ResourceSlot::Unmap, {{0}, {0}});
        return buffer;
    };
    constexpr std::array<float, 12> positions{-1.f,-1.f,0.f,1.f, 3.f,-1.f,0.f,1.f, -1.f,3.f,0.f,1.f};
    constexpr std::array<u32, 4> words{3u, 11u, 29u, 47u};
    const GuestAddr positions_buffer = upload({reinterpret_cast<const u8*>(positions.data()), sizeof(positions)});
    const GuestAddr values_buffer = upload({reinterpret_cast<const u8*>(words.data()), sizeof(words)});
    const GuestAddr constants = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, 512u);
    ASSERT_EQ(h->com(constants, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];
    h->w64(kVb + vb.BufferLocation, h->gpu_va(positions_buffer));
    h->w32(kVb + vb.SizeInBytes, sizeof(positions));
    h->w32(kVb + vb.StrideInBytes, 4u * sizeof(float));
    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    h->w32(kView + vp.Width, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + vp.Height, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + vp.MaxDepth, std::bit_cast<u32>(1.f));
    const auto& rc = layout::D3D12_RECT[GetParam()];
    h->w32(kRect + rc.right, kExtent);
    h->w32(kRect + rc.bottom, kExtent);
    const GuestAddr color = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        kExtent, kExtent, kFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, kPitch * kExtent);
    const u64 rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false));
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    h->write_ptr(kRtv, rtv);

    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 96u, true);
    const u64 stride = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                              {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    ASSERT_NE(stride, 0u);
    const u64 cpu = h->cpu_start(heap);
    const u64 gpu = h->gpu_start(heap);
    const auto& sv = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    const auto write_srv = [&](u32 offset, u32 element) {
        h->zero(kDesc, sv.size);
        h->w32(kDesc + sv.Format, DXGI_FORMAT_R32_UINT);
        h->w32(kDesc + sv.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        h->w32(kDesc + sv.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w64(kDesc + sv.Buffer_FirstElement, element);
        h->w32(kDesc + sv.Buffer_NumElements, 1u);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{values_buffer}, {kDesc}, {cpu + (4u + offset) * stride}});
    };
    write_srv(0u, 0u);
    write_srv(19u, 1u);
    write_srv(57u, 2u);
    write_srv(80u, 3u);
    const GuestAddr list = h->list(dev, pso);
    h->write_ptr(kArray, heap);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
    (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                 {{0}, Harness::wide(gpu + 4u * stride)});
    for (u32 stage = 0; stage < 2u; ++stage) {
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                     {{stage + 1u}, Harness::wide(h->gpu_va(constants) + 256u * stage)});
    }
    (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology, {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
    (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVb}});
    (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
    (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kRect}});
    (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets, {{1}, {kRtv}, {0}, {0}});
    (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{3}, {1}, {0}, {0}});
    h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, readback, color, kFormat, kExtent, kExtent);
    h->transition(list, color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);

    const bool enabled = switches::d3d12::d3d12_runtime_table_window_reach.enabled();
    const auto execute = [&](u32 vb_bound, u32 pb_bound, u32 v, u32 p, u32 dirty_count) {
        h->w32(mapped + kBoundByte, vb_bound);
        h->w32(mapped + 256u + kBoundByte, pb_bound);
        namespace fp = ::vitreo::graphics::frame_profile;
        const bool was_enabled = fp::enabled();
        fp::set_enabled_for_testing(true);
        (void)fp::take();
        h->run_closed(dev, queue, list);
        std::array<char, 4096> reasons{};
        fp::format_reasons(reasons.data(), reasons.size());
        const auto profile = fp::take();
        fp::set_enabled_for_testing(was_enabled);
        EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)], dirty_count);
        EXPECT_EQ(std::string_view(reasons.data()).find("window-runtime-table-bound=2.0") !=
                  std::string_view::npos, enabled);
        const auto pixels = h->read_back(readback, kPitch * kExtent);
        const std::array<u32, 4> expected{v, p, 17u, 23u};
        for (u32 y = 0; y < kExtent; ++y) {
            for (u32 x = 0; x < kExtent; ++x) {
                std::array<u32, 4> pixel_words{};
                std::memcpy(pixel_words.data(), pixels.data() + kPitch * y + sizeof(pixel_words) * x,
                            sizeof(pixel_words));
                EXPECT_EQ(pixel_words, expected);
            }
        }
    };
    execute(1u, 3u, words[1], words[2], enabled ? 3u : 4u);
    // Keep the decoy tail dirty and prove each shader reads its own live b0.
    write_srv(80u, 2u);
    execute(3u, 1u, words[2], words[1], enabled ? 0u : 1u);
}

// a22 "cbv" (tools/oracle_probe/d3d12_a22_heapwin_probe.c; reads 64/64 on
// WARP and an RTX 4080 SUPER): resource binding tier 3 "full heap" CBVs. The
// shader's last unbounded range is a ConstantBuffer array and it has a raw
// UAV, whose view-size side buffer used to land inside a runtime CBV array
// (Metal refused the argument buffer: "id set location ... minimum is ...").
// 2000 CBVs, each 256 bytes of one upload buffer; thread t reads
// cbs[(t * 37 + 5) % 2000].v.y.
TEST_P(D3D12MetalTest, UnboundedCbvTableReadsTheWholeHeap) {
    // Asserts what the execute-time replay counts and where it keeps its
    // scratch; a list translated at Close does that work at Close.
    h->manager->frontend().m_close_translate_off = true;
    constexpr u32 kViews = 2000;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc rs;
    RootParameter uav_table;
    uav_table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav_table.ranges.push_back(uav);
    RootParameter cbv_table;
    cbv_table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange cbv;
    cbv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    cbv.num_descriptors = 0xFFFFFFFFu;
    cbv.register_space = 1;
    cbv_table.ranges.push_back(cbv);
    rs.parameters = {uav_table, cbv_table};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(h->memory.write_bytes(kShader, heapwin_cs_cbv, sizeof(heapwin_cs_cbv))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(heapwin_cs_cbv));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const GuestAddr blocks = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ,
                                       kViews * 256u);
    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 256,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    ASSERT_EQ(h->com(blocks, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr mapped = h->read_ptr(kOut2);
    for (u32 k = 0; k < kViews; ++k) {
        h->w32(mapped + k * 256u, k);
        h->w32(mapped + k * 256u + 4u, 0x20000u + k * 3u);
    }
    (void)h->com(blocks, ResourceSlot::Unmap, {{0}, {0}});
    const u64 va = h->gpu_va(blocks);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews + 1, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    const u64 cpu = h->cpu_start(heap);
    const u64 gpu = h->gpu_start(heap);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_R32_TYPELESS);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 64);
    h->w32(kDesc + ul.Buffer_Flags, D3D12_BUFFER_UAV_FLAG_RAW);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{out}, {0}, {kDesc}, {cpu}});
    const auto write_cbv = [&](u64 handle, u64 address) {
        // D3D12_CONSTANT_BUFFER_VIEW_DESC: BufferLocation (UINT64),
        // SizeInBytes (UINT) -- the same layout in x86 and x64.
        h->w64(kDesc, address);
        h->w32(kDesc + 8, 256);
        h->w32(kDesc + 12, 0);
        (void)h->com(dev, DeviceSlot::CreateConstantBufferView, {{kDesc}, {handle}});
    };
    for (u32 k = 0; k < kViews; ++k) {
        write_cbv(cpu + (1u + k) * u64{increment}, va + k * 256u);
    }
    const GuestAddr list = h->list(dev, pso);
    h->write_ptr(kArray, heap);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{0}, Harness::wide(gpu)});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{1}, Harness::wide(gpu + increment)});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    h->transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {out}, Harness::wide(0),
                  Harness::wide(256)});
    h->transition(list, out, D3D12_RESOURCE_STATE_COPY_SOURCE,
                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);

    constexpr std::array<u32, 2> replacement_values{0x50981u, 0x60609u};
    const auto submit = [&](bool rewritten) {
        SCOPED_TRACE(rewritten);
        namespace fp = ::vitreo::graphics::frame_profile;
        const bool profile_enabled = fp::enabled();
        fp::set_enabled_for_testing(true);
        (void)fp::take();
        h->run_closed(dev, queue, list);
        const auto profile = fp::take();
        fp::set_enabled_for_testing(profile_enabled);
        EXPECT_EQ(profile.counters[static_cast<usize>(fp::Counter::WindowResolves)],
                  rewritten ? replacement_values.size() : kViews + 1u);
        const auto got = h->read_back(readback, 256);
        for (u32 t = 0; t < 64; ++t) {
            const u32 i = (t * 37u + 5u) % kViews;
            const u32 expected = rewritten && t < replacement_values.size()
                ? replacement_values[t] : 0x20000u + i * 3u;
            u32 value = 0;
            std::memcpy(&value, got.data() + t * sizeof(value), sizeof(value));
            EXPECT_EQ(value, expected) << "thread " << t << " CBV " << i;
        }
    };
    submit(false);

    // Both changed views resolve in one dirty snapshot. They target the two
    // slices of a different resource in reverse address order.
    const GuestAddr replacement = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, 2 * 256u);
    ASSERT_EQ(h->com(replacement, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr replacement_map = h->read_ptr(kOut2);
    const u64 replacement_va = h->gpu_va(replacement);
    ASSERT_NE(replacement_va, va);
    const GuestAddr offline =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, false);
    const u64 offline_cpu = h->cpu_start(offline);
    for (u32 t = 0; t < replacement_values.size(); ++t) {
        const u32 i = (t * 37u + 5u) % kViews;
        const usize offset = (replacement_values.size() - 1u - t) * 256u;
        h->w32(replacement_map + offset + 4u, replacement_values[t]);
        const u64 source = offline_cpu + t * u64{increment};
        write_cbv(source, replacement_va + offset);
        (void)h->com(dev, DeviceSlot::CopyDescriptorsSimple,
                     {{1}, {cpu + (1u + i) * u64{increment}}, {source},
                      {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    }
    (void)h->com(replacement, ResourceSlot::Unmap, {{0}, {0}});
    submit(true);

    // A null CBV (BufferLocation 0) reads 0; its slot names zeros, not
    // address 0, and takes a view again.
    const u64 first = cpu + (1u + 5u) * u64{increment};
    const auto thread_0 = [&] {
        h->run_closed(dev, queue, list);
        std::array<u32, 2> got{};
        const auto bytes = h->read_back(readback, 256);
        std::memcpy(got.data(), bytes.data(), sizeof(got));
        EXPECT_EQ(got[1], replacement_values[1]);
        return got[0];
    };
    h->zero(kDesc, 16);
    (void)h->com(dev, DeviceSlot::CreateConstantBufferView, {{kDesc}, {first}});
    EXPECT_EQ(thread_0(), 0u);
    EXPECT_NE(h->manager->frontend().m_null_constants, nullptr);
    write_cbv(first, va + 7u * 256u);
    EXPECT_EQ(thread_0(), 0x20000u + 7u * 3u);
}


// a03 [samplers] on the GPU: a shader model 5.0 compute shader (cs_samplers)
// samples through descriptor-table samplers whose BorderColor is none of
// Metal's three colours. Windows (WARP and the RTX 4080) returns the colour
// itself, (0.25, 0.5, 0.75, 1), for the border sample at (1.5, 0.25); the
// translation's border twin carries it.
TEST_P(D3D12MetalTest, ShaderModel50DescriptorSamplerKeepsACustomBorderColour) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter views;
    views.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = 1;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav.offset_in_descriptors_from_table_start = 1;
    views.ranges = {srv, uav};
    RootParameter samplers;
    samplers.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange sampler_range;
    sampler_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    sampler_range.num_descriptors = 4;
    samplers.ranges = {sampler_range};
    rs.parameters = {views, samplers};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(h->memory
                    .write_bytes(kShader, g_sh_cs_samplers, sizeof(g_sh_cs_samplers))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_samplers));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const GuestAddr tex = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0);
    const GuestAddr data =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const GuestAddr sampler_heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    const u32 sampler_increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER}}));
    ASSERT_NE(increment, 0u);
    ASSERT_NE(sampler_increment, 0u);
    (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                 {{tex}, {0}, {h->cpu_start(heap)}});
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_UNKNOWN);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 16);
    h->w32(kDesc + ul.Buffer_StructureByteStride, 16);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {h->cpu_start(heap) + increment}});
    // Every sampler: POINT, BORDER, colour (0.25, 0.5, 0.75, 1).
    const auto& sd = layout::D3D12_SAMPLER_DESC[GetParam()];
    for (u32 i = 0; i < 4; ++i) {
        h->zero(kDesc, sd.size);
        h->w32(kDesc + sd.AddressU, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
        h->w32(kDesc + sd.AddressV, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
        h->w32(kDesc + sd.AddressW, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
        h->w32(kDesc + sd.ComparisonFunc, D3D12_COMPARISON_FUNC_NEVER);
        const float border[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        for (u32 c = 0; c < 4; ++c) {
            u32 bits = 0;
            std::memcpy(&bits, &border[c], 4);
            h->w32(kDesc + sd.BorderColor + c * 4u, bits);
        }
        h->w32(kDesc + sd.MaxLOD, 0x7f7fffffu);  // D3D12_FLOAT32_MAX
        (void)h->com(dev, DeviceSlot::CreateSampler,
                     {{kDesc}, {h->cpu_start(sampler_heap) + i * sampler_increment}});
    }

    const GuestAddr list = h->list(dev, pso);
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    h->write_ptr(kArray, heap);
    h->write_ptr(kArray + (GetParam() ? 8u : 4u), sampler_heap);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{2}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{0}, Harness::wide(h->gpu_start(heap))});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{1}, Harness::wide(h->gpu_start(sampler_heap))});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                  Harness::wide(256)});
    h->run(dev, queue, list);

    const std::vector<u8> out = h->read_back(readback, 256);
    // o[6]: s3 at (1.5, 0.25), all border.
    u32 got[4] = {};
    std::memcpy(got, out.data() + 6 * 16, 16);
    EXPECT_EQ(got[0], 0x3e800000u);
    EXPECT_EQ(got[1], 0x3f000000u);
    EXPECT_EQ(got[2], 0x3f400000u);
    EXPECT_EQ(got[3], 0x3f800000u);
}

// A (0,0,0,1) border, POINT, all border, through R8G8B8A8_UNORM views with
// several Shader4ComponentMappings and through A8_UNORM. Expected texels are
// WARP's (tests/oracle_data/d3d12_border_mapping.expected): the border colour
// goes through the view's mapping.
TEST_P(D3D12MetalTest, OpaqueBlackBorderFollowsTheViewItIsSampledThrough) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter views;
    views.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = 1;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav.offset_in_descriptors_from_table_start = 1;
    views.ranges = {srv, uav};
    RootParameter samplers;
    samplers.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange sampler_range;
    sampler_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    sampler_range.num_descriptors = 4;
    samplers.ranges = {sampler_range};
    rs.parameters = {views, samplers};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(h->memory
                    .write_bytes(kShader, g_sh_cs_samplers, sizeof(g_sh_cs_samplers))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_samplers));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const GuestAddr rgba8 = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 2, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    const GuestAddr a8 = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 2, DXGI_FORMAT_A8_UNORM, 0);
    const GuestAddr data =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, true);
    const GuestAddr sampler_heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    const u32 sampler_increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER}}));
    ASSERT_NE(increment, 0u);
    ASSERT_NE(sampler_increment, 0u);
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_UNKNOWN);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 16);
    h->w32(kDesc + ul.Buffer_StructureByteStride, 16);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {h->cpu_start(heap) + increment}});
    // Every sampler: POINT, BORDER, colour (0, 0, 0, 1).
    const auto& sd = layout::D3D12_SAMPLER_DESC[GetParam()];
    for (u32 i = 0; i < 4; ++i) {
        h->zero(kDesc, sd.size);
        h->w32(kDesc + sd.AddressU, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
        h->w32(kDesc + sd.AddressV, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
        h->w32(kDesc + sd.AddressW, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
        h->w32(kDesc + sd.ComparisonFunc, D3D12_COMPARISON_FUNC_NEVER);
        const float border[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        for (u32 c = 0; c < 4; ++c) {
            u32 bits = 0;
            std::memcpy(&bits, &border[c], 4);
            h->w32(kDesc + sd.BorderColor + c * 4u, bits);
        }
        h->w32(kDesc + sd.MaxLOD, 0x7f7fffffu);  // D3D12_FLOAT32_MAX
        (void)h->com(dev, DeviceSlot::CreateSampler,
                     {{kDesc}, {h->cpu_start(sampler_heap) + i * sampler_increment}});
    }

    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    // o[6]: s3 at (1.5, 0.25), all border. The sampler heap is never written
    // again, so a cached sampler binding must notice the A8_UNORM view.
    const auto border_through = [&](GuestAddr tex, u32 format, u32 mapping) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, format);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE2D);
        h->w32(kDesc + sl.Shader4ComponentMapping, mapping);
        h->w32(kDesc + sl.Texture2D_MipLevels, 1);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{tex}, {kDesc}, {h->cpu_start(heap)}});
        const GuestAddr list = h->list(dev, pso);
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        h->write_ptr(kArray, heap);
        h->write_ptr(kArray + (GetParam() ? 8u : 4u), sampler_heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{2}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(heap))});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{1}, Harness::wide(h->gpu_start(sampler_heap))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                      Harness::wide(256)});
        h->transition(list, data, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        h->run(dev, queue, list);
        const std::vector<u8> out = h->read_back(readback, 256);
        std::array<float, 4> got{};
        std::memcpy(got.data(), out.data() + 6 * 16, 16);
        return got;
    };
    const auto mapping = [](u32 r, u32 g, u32 blue, u32 a) {
        return r | (g << 3u) | (blue << 6u) | (a << 9u) | (1u << 12u);
    };
    using Texel = std::array<float, 4>;
    const u32 identity = mapping(0, 1, 2, 3);
    const auto custom_border =
        static_cast<unsigned>(::vitreo::graphics::SamplerFeature::CustomBorder);
    const auto opaque_views = [&] {
        EXPECT_EQ(border_through(rgba8, DXGI_FORMAT_R8G8B8A8_UNORM, identity), (Texel{0, 0, 0, 1}));
        EXPECT_EQ(border_through(rgba8, DXGI_FORMAT_R8G8B8A8_UNORM, mapping(0, 0, 0, 0)), (Texel{0, 0, 0, 0}));
        EXPECT_EQ(border_through(rgba8, DXGI_FORMAT_R8G8B8A8_UNORM, mapping(0, 0, 0, 5)), (Texel{0, 0, 0, 1}));
        EXPECT_EQ(border_through(rgba8, DXGI_FORMAT_R8G8B8A8_UNORM, mapping(3, 2, 1, 0)), (Texel{1, 0, 0, 0}));
        EXPECT_EQ(border_through(rgba8, DXGI_FORMAT_R8G8B8A8_UNORM, mapping(3, 3, 3, 3)), (Texel{1, 1, 1, 1}));
    };
    opaque_views();
    // An A8_UNORM view the draw does not read changes nothing.
    h->zero(kDesc, sl.size);
    h->w32(kDesc + sl.Format, DXGI_FORMAT_A8_UNORM);
    h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE2D);
    h->w32(kDesc + sl.Shader4ComponentMapping, identity);
    h->w32(kDesc + sl.Texture2D_MipLevels, 1);
    (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                 {{a8}, {kDesc}, {h->cpu_start(heap) + 2u * increment}});
    opaque_views();
    EXPECT_EQ(border_through(a8, DXGI_FORMAT_A8_UNORM, identity), (Texel{0, 0, 0, 1}));
    EXPECT_EQ(::vitreo::graphics::enabled_sampler_features() & custom_border, 0u)
        << "the blend belongs to the pipeline that draws with it";
    opaque_views();
}

// The same border through a heap window (cs_5_1), in a list translated at
// Close: Metal's own opaque black is used while no view in the shader's reach
// needs the blend, and Learn (root signature 1.0: DESCRIPTORS_VOLATILE) lets
// such a view be written between Close and ExecuteCommandLists.
// heapwin_cs_smp: thread t samples stex (t0) at (-3, -3) through sampler
// (t * 37 + 5) % 2048 of an unbounded table into a raw UAV (u0).
TEST_P(D3D12MetalTest, CloseTranslatedOpaqueBlackBorderFollowsTheViewItRunsWith) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    constexpr u32 kSamplers = 2048;
    constexpr u32 kThreads = 64;

    RootSignatureDesc rs;
    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = 1;
    RootParameter views;
    views.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    views.ranges = {srv};
    RootDescriptorRange sampler_range;
    sampler_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    sampler_range.num_descriptors = 0xFFFFFFFFu;
    RootParameter samplers;
    samplers.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    samplers.ranges = {sampler_range};
    RootParameter output;
    output.parameter_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rs.parameters = {views, samplers, output};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(h->memory.write_bytes(kShader, heapwin_cs_smp, sizeof(heapwin_cs_smp)).is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(heapwin_cs_smp));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    ASSERT_NE(root, 0u);
    ASSERT_NE(pso, 0u);

    const auto texture = [&](u32 format) {
        return h->resource(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                           D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 2, format, 0);
    };
    const GuestAddr rgba8 = texture(DXGI_FORMAT_R8G8B8A8_UNORM);
    const GuestAddr a8 = texture(DXGI_FORMAT_A8_UNORM);
    constexpr u32 kBytes = kThreads * 16u;
    const GuestAddr data =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kBytes,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback =
        h->buffer(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kBytes);
    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const GuestAddr sampler_heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplers, true);
    const auto increment = [&](u32 type) {
        return static_cast<u32>(
            h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize, {{type}}));
    };
    const u32 view_increment = increment(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const u32 sampler_increment = increment(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    // Every sampler: POINT, BORDER, colour (0, 0, 0, 1).
    const auto& sd = layout::D3D12_SAMPLER_DESC[GetParam()];
    h->zero(kDesc, sd.size);
    h->w32(kDesc + sd.AddressU, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
    h->w32(kDesc + sd.AddressV, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
    h->w32(kDesc + sd.AddressW, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
    h->w32(kDesc + sd.ComparisonFunc, D3D12_COMPARISON_FUNC_NEVER);
    h->w32(kDesc + sd.BorderColor + 12u, 0x3f800000u);  // 1.0f
    h->w32(kDesc + sd.MaxLOD, 0x7f7fffffu);             // D3D12_FLOAT32_MAX
    for (u32 i = 0; i < kSamplers; ++i) {
        (void)h->com(dev, DeviceSlot::CreateSampler,
                     {{kDesc}, {h->cpu_start(sampler_heap) + i * sampler_increment}});
    }

    struct View {
        GuestAddr texture;
        u32 format;
    };
    const View plain{rgba8, DXGI_FORMAT_R8G8B8A8_UNORM};
    const View alpha{a8, DXGI_FORMAT_A8_UNORM};
    const auto& sl = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[GetParam()];
    const auto write_view = [&](const View& view, u32 slot) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Format, view.format);
        h->w32(kDesc + sl.ViewDimension, D3D12_SRV_DIMENSION_TEXTURE2D);
        h->w32(kDesc + sl.Shader4ComponentMapping, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        h->w32(kDesc + sl.Texture2D_MipLevels, 1);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{view.texture}, {kDesc}, {h->cpu_start(heap) + slot * view_increment}});
    };
    Frontend& frontend = h->manager->frontend();
    // The view the table holds at Close, and the one written over it before
    // the list runs.
    const auto expect_border = [&](const View& closed, const View& executed, const char* what) {
        SCOPED_TRACE(what);
        write_view(closed, 0);
        const GuestAddr list = h->list(dev, pso);
        h->write_ptr(kArray, heap);
        h->write_ptr(kArray + (GetParam() ? 8u : 4u), sampler_heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{2}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(heap))});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                     {{1}, Harness::wide(h->gpu_start(sampler_heap))});
        (void)h->com(list, GraphicsCommandListSlot::SetComputeRootUnorderedAccessView,
                     {{2}, Harness::wide(h->gpu_va(data))});
        (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
        h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                      Harness::wide(kBytes)});
        h->transition(list, data, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        EXPECT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
        frontend.drain_close_translations();
        write_view(executed, 0);
        h->run_closed(dev, queue, list);
        const std::vector<u8> out = h->read_back(readback, kBytes);
        std::array<std::array<float, 4>, kThreads> got{};
        ASSERT_EQ(out.size(), sizeof(got));
        std::memcpy(got.data(), out.data(), sizeof(got));
        for (u32 t = 0; t < kThreads; ++t) {
            EXPECT_EQ(got[t], (std::array<float, 4>{0, 0, 0, 1})) << "thread " << t;
        }
    };
    namespace profile = ::vitreo::graphics::compile_profile;
    const auto blended = [] {
        return profile::snapshot().samplers[profile::SamplerRecordBorderTwin];
    };
    const u64 translating = frontend.close_translating() ? 1u : 0u;
    const u64 blended_before = blended();
    const CloseCounts counts(frontend);
    expect_border(plain, plain, "colour view");
    // An A8_UNORM view no table of the draw reaches changes nothing.
    write_view(alpha, 1);
    expect_border(plain, plain, "colour view beside an unread A8_UNORM one");
    EXPECT_EQ(blended(), blended_before) << "Metal's own opaque black";
    EXPECT_EQ(frontend.m_close_translated.load() - counts.translated, 2u * translating);
    EXPECT_EQ(frontend.m_close_stale.load(), counts.stale);

    expect_border(plain, alpha, "an A8_UNORM view written after Close");
    EXPECT_GT(blended(), blended_before);
    EXPECT_EQ(frontend.m_close_stale.load() - counts.stale, translating);
    // The blend is right for every view: nothing to take back.
    expect_border(alpha, plain, "an A8_UNORM view replaced after Close");
    expect_border(alpha, alpha, "A8_UNORM view");
    EXPECT_EQ(frontend.m_close_stale.load() - counts.stale, translating);
}

// MINIMUM_ / MAXIMUM_ filters through descriptor-table samplers created
// after the pipeline (the translation cannot know them; the shader's
// out-of-line reduction runs on the sampler-state record's flag). The
// expected texels follow D3D11.3 5.9.4.5.6 ("the min() or max() of the
// texels fetched, on a per-component basis", a zero-weight texel not
// counting) with 7.18.7/7.18.8 addressing on cs_samplers' 2x2 texture:
//   T00 (1,6,3,.5)  T10 (5,2,7,.25)  T01 (3,4,1,.75)  T11 (2,8,5,1)
// s0 MAXIMUM_MIN_MAG_MIP_LINEAR, s1 MINIMUM_MIN_MAG_MIP_LINEAR, s2
// MIN_MAG_MIP_LINEAR (no reduction), s3 MAXIMUM_MIN_MAG_MIP_POINT; CLAMP.
TEST_P(D3D12MetalTest, DescriptorTableMinMaxSamplersCreatedAfterThePipelineReduce) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    RootParameter views;
    views.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange srv;
    srv.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.num_descriptors = 1;
    RootDescriptorRange uav;
    uav.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.num_descriptors = 1;
    uav.offset_in_descriptors_from_table_start = 1;
    views.ranges = {srv, uav};
    RootParameter samplers;
    samplers.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    RootDescriptorRange sampler_range;
    sampler_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    sampler_range.num_descriptors = 4;
    samplers.ranges = {sampler_range};
    rs.parameters = {views, samplers};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error),
              S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root =
        h->made(h->com(dev, DeviceSlot::CreateRootSignature,
                       {{0}, {kBlob}, {blob.size()},
                        {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(h->memory
                    .write_bytes(kShader, g_sh_cs_samplers, sizeof(g_sh_cs_samplers))
                    .is_ok());
    const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[GetParam()];
    h->zero(kDesc, cl.size);
    h->write_ptr(kDesc + cl.pRootSignature, root);
    h->write_ptr(kDesc + cl.CS_pShaderBytecode, kShader);
    h->write_ptr(kDesc + cl.CS_BytecodeLength, sizeof(g_sh_cs_samplers));
    const GuestAddr pso =
        h->made(h->com(dev, DeviceSlot::CreateComputePipelineState,
                       {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));

    const float texels[4][4] = {
        {1.0f, 6.0f, 3.0f, 0.5f}, {5.0f, 2.0f, 7.0f, 0.25f},   // row 0
        {3.0f, 4.0f, 1.0f, 0.75f}, {2.0f, 8.0f, 5.0f, 1.0f}};  // row 1
    const GuestAddr tex = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0);
    const GuestAddr upload = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, 512);
    ASSERT_EQ(h->com(upload, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
    const GuestAddr src = h->read_ptr(kOut2);
    ASSERT_TRUE(h->memory.write_bytes(src, reinterpret_cast<const u8*>(texels[0]), 32).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(src + 256, reinterpret_cast<const u8*>(texels[2]), 32).is_ok());
    (void)h->com(upload, ResourceSlot::Unmap, {{0}, {0}});
    const GuestAddr data =
        h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
    const GuestAddr sampler_heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4, true);
    const u32 increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}}));
    const u32 sampler_increment = static_cast<u32>(h->com(
        dev, DeviceSlot::GetDescriptorHandleIncrementSize,
        {{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER}}));
    (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                 {{tex}, {0}, {h->cpu_start(heap)}});
    const auto& ul = layout::D3D12_UNORDERED_ACCESS_VIEW_DESC[GetParam()];
    h->zero(kDesc, ul.size);
    h->w32(kDesc + ul.Format, DXGI_FORMAT_UNKNOWN);
    h->w32(kDesc + ul.ViewDimension, D3D12_UAV_DIMENSION_BUFFER);
    h->w32(kDesc + ul.Buffer_NumElements, 16);
    h->w32(kDesc + ul.Buffer_StructureByteStride, 16);
    (void)h->com(dev, DeviceSlot::CreateUnorderedAccessView,
                 {{data}, {0}, {kDesc}, {h->cpu_start(heap) + increment}});
    // D3D12_FILTER: MAXIMUM_ 0x180, MINIMUM_ 0x100, + MIN_MAG_MIP_LINEAR 0x15.
    const u32 filters[4] = {0x195u, 0x115u, 0x15u, 0x180u};
    const auto& sd = layout::D3D12_SAMPLER_DESC[GetParam()];
    for (u32 i = 0; i < 4; ++i) {
        h->zero(kDesc, sd.size);
        h->w32(kDesc + sd.Filter, filters[i]);
        h->w32(kDesc + sd.AddressU, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        h->w32(kDesc + sd.AddressV, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        h->w32(kDesc + sd.AddressW, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        h->w32(kDesc + sd.ComparisonFunc, D3D12_COMPARISON_FUNC_NEVER);
        h->w32(kDesc + sd.MaxLOD, 0x7f7fffffu);  // D3D12_FLOAT32_MAX
        (void)h->com(dev, DeviceSlot::CreateSampler,
                     {{kDesc}, {h->cpu_start(sampler_heap) + i * sampler_increment}});
    }

    const GuestAddr list = h->list(dev, pso);
    {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[GetParam()];
        h->zero(kDesc, l.size);
        h->zero(kDesc2, l.size);
        h->write_ptr(kDesc + l.pResource, tex);
        h->w32(kDesc + l.Type, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
        h->w32(kDesc + l.SubresourceIndex, 0);
        h->write_ptr(kDesc2 + l.pResource, upload);
        h->w32(kDesc2 + l.Type, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Format,
               DXGI_FORMAT_R32G32B32A32_FLOAT);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Width, 2);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Height, 2);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_Depth, 1);
        h->w32(kDesc2 + l.PlacedFootprint_Footprint_RowPitch, 256);
        (void)h->com(list, GraphicsCommandListSlot::CopyTextureRegion,
                     {{kDesc}, {0}, {0}, {0}, {kDesc2}, {0}});
    }
    h->transition(list, tex, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootSignature, {{root}});
    h->write_ptr(kArray, heap);
    h->write_ptr(kArray + (GetParam() ? 8u : 4u), sampler_heap);
    (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{2}, {kArray}});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{0}, Harness::wide(h->gpu_start(heap))});
    (void)h->com(list, GraphicsCommandListSlot::SetComputeRootDescriptorTable,
                 {{1}, Harness::wide(h->gpu_start(sampler_heap))});
    (void)h->com(list, GraphicsCommandListSlot::Dispatch, {{1}, {1}, {1}});
    h->transition(list, data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                 {{readback}, Harness::wide(0), {data}, Harness::wide(0),
                  Harness::wide(256)});
    h->run(dev, queue, list);

    const std::vector<u8> out = h->read_back(readback, 256);
    const float expected[8][4] = {
        {1, 6, 3, 0.5f},     // o0 s0 MAX at T00's centre: T00 alone
        {2, 8, 5, 1},        // o1 s0 MAX at (1.25, .75), clamped: T11
        {1, 2, 3, 0.25f},    // o2 s1 MIN between T00 and T10
        {1, 2, 1, 0.25f},    // o3 s1 MIN at the centre: all four
        {5, 2, 7, 0.25f},    // o4 s2 LINEAR at (1.25, .25), clamped: T10
        {3, 4, 1, 0.75f},    // o5 s2 LINEAR at (-.25, .75), clamped: T01
        {5, 2, 7, 0.25f},    // o6 s3 MAX POINT at (1.5, .25): T10
        {2, 8, 5, 1}};       // o7 s3 MAX POINT at (.75, .75): T11
    for (u32 o = 0; o < 8; ++o) {
        float got[4] = {};
        std::memcpy(got, out.data() + o * 16, 16);
        for (u32 c = 0; c < 4; ++c) {
            EXPECT_EQ(got[c], expected[o][c]) << "o[" << o << "] component " << c;
        }
    }
}


namespace {
std::shared_ptr<::vitreo::graphics::BackendBuffer> record_test_buffer(const std::vector<u32>& words) {
    ::vitreo::graphics::BackendBufferDesc desc{};
    desc.byte_width = words.size() * sizeof(u32);
    desc.shader_resource = true;
    desc.constant_buffer = true;
    return ::vitreo::graphics::MetalDevice::instance().create_buffer(desc, words.data());
}
void expect_record_bytes(const std::shared_ptr<::vitreo::graphics::BackendBuffer>& buffer,
                          const std::vector<u32>& expected) {
    ASSERT_TRUE(buffer && buffer->valid());
    std::vector<u32> actual(expected.size());
    ASSERT_TRUE(buffer->read(0, actual.data(), actual.size() * sizeof(u32)));
    EXPECT_EQ(actual, expected);
}
}

TEST(SamplerRecordBufferCacheMetal, ExactWordsReuseImmutableStorage) {
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP();
    SamplerRecordBufferCache cache;
    std::vector<u32> words(::vitreo::graphics::kSamplerStateRecordWords, 0u);
    const auto original = words;
    auto first = record_test_buffer(words);
    ASSERT_TRUE(cache.remember(words, first));
    EXPECT_EQ(cache.find(words).get(), first.get());
    words[0] = std::bit_cast<u32>(1.0f);
    EXPECT_FALSE(cache.find(words));
    auto second = record_test_buffer(words);
    ASSERT_TRUE(cache.remember(words, second));
    EXPECT_EQ(cache.find(words).get(), second.get());
    EXPECT_EQ(cache.find(original).get(), first.get());
    expect_record_bytes(first, original);
    expect_record_bytes(second, words);
    words.push_back(0u);
    EXPECT_FALSE(cache.find(words));
}

TEST(SamplerRecordBufferCacheMetal, EvictionPreservesCallerReferences) {
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP();
    std::vector<u32> a(::vitreo::graphics::kSamplerStateRecordWords, 0u), b = a, c = a;
    b[0] = std::bit_cast<u32>(1.0f);
    c[0] = std::bit_cast<u32>(2.0f);
    const usize budget = a.size() * sizeof(u32) * 4u;
    SamplerRecordBufferCache cache(2, budget);
    auto first = record_test_buffer(a);
    auto second = record_test_buffer(b);
    auto third = record_test_buffer(c);
    ASSERT_TRUE(cache.remember(a, first));
    ASSERT_TRUE(cache.remember(b, second));
    ASSERT_EQ(cache.find(a).get(), first.get());
    ASSERT_TRUE(cache.remember(c, third));
    EXPECT_FALSE(cache.find(b));
    EXPECT_EQ(cache.find(a).get(), first.get());
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_LE(cache.retained_bytes(), budget);
    expect_record_bytes(second, b);
}

TEST(SamplerRecordBufferCacheMetal, OversizedAndInvalidEntriesAreNotRetained) {
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP();
    std::vector<u32> words(::vitreo::graphics::kSamplerStateRecordWords, 0u);
    auto buffer = record_test_buffer(words);
    SamplerRecordBufferCache too_small(2, words.size() * sizeof(u32));
    EXPECT_FALSE(too_small.remember(words, buffer));
    EXPECT_FALSE(too_small.find(words));
    expect_record_bytes(buffer, words);
    SamplerRecordBufferCache cache;
    EXPECT_FALSE(cache.remember(words, {}));
    EXPECT_FALSE(cache.remember({}, buffer));
    auto shorter = words;
    shorter.pop_back();
    EXPECT_FALSE(cache.remember(shorter, buffer));
    EXPECT_EQ(cache.size(), 0u);
}

TEST(SamplerRecordBufferCacheMetal, CacheOwnsAndReleasesItsReferences) {
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP();
    std::weak_ptr<const ::vitreo::graphics::BackendBuffer> weak;
    {
        SamplerRecordBufferCache cache;
        std::vector<u32> words(::vitreo::graphics::kSamplerStateRecordWords, 0u);
        auto buffer = record_test_buffer(words);
        weak = buffer;
        ASSERT_TRUE(cache.remember(words, buffer));
        buffer.reset();
        EXPECT_FALSE(weak.expired());
    }
    EXPECT_TRUE(weak.expired());
}

TEST_P(D3D12MetalTest, PlacedTextureStagedPublicationIsVisibleToReplay) {
    constexpr u32 extent = 4;
    constexpr u32 format = DXGI_FORMAT_R8G8B8A8_UNORM;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    const GuestAddr list = h->list(dev);
    const GuestAddr out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                   D3D12_RESOURCE_STATE_COPY_DEST, extent * 256u);
    const u64 rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false));
    const GuestAddr fence = h->made(h->com(dev, DeviceSlot::CreateFence,
        {Harness::wide(0), {0}, {h->iid(IID_ID3D12FENCE)}, {kOut}}));
    ASSERT_NE(fence, 0u);
    const auto& hd = layout::D3D12_HEAP_DESC[GetParam()];
    h->zero(kDesc, hd.size);
    h->w64(kDesc + hd.SizeInBytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
    h->w32(kDesc + hd.Properties_Type, D3D12_HEAP_TYPE_DEFAULT);
    h->w32(kDesc + hd.Flags, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES);
    const GuestAddr heap = h->made(h->com(dev, DeviceSlot::CreateHeap,
        {{kDesc}, {h->iid(IID_ID3D12HEAP)}, {kOut}}));
    ASSERT_NE(heap, 0u);
    const auto& rd = layout::D3D12_RESOURCE_DESC[GetParam()];
    h->zero(kDesc, rd.size);
    h->w32(kDesc + rd.Dimension, D3D12_RESOURCE_DIMENSION_TEXTURE2D);
    h->w64(kDesc + rd.Width, extent);
    h->w32(kDesc + rd.Height, extent);
    ASSERT_TRUE(h->memory.write_u16(kDesc + rd.DepthOrArraySize, 1).is_ok());
    ASSERT_TRUE(h->memory.write_u16(kDesc + rd.MipLevels, 1).is_ok());
    h->w32(kDesc + rd.Format, format);
    h->w32(kDesc + rd.SampleDesc_Count, 1);
    h->w32(kDesc + rd.Flags, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr texture = h->made(h->com(dev, DeviceSlot::CreatePlacedResource,
        {{heap}, Harness::wide(0), {kDesc}, {D3D12_RESOURCE_STATE_RENDER_TARGET},
         {0}, {h->iid(IID_ID3D12RESOURCE)}, {kOut}}));
    ASSERT_NE(texture, 0u);
    auto& frontend = h->manager->frontend();
    const bool staged = switches::d3d12::d3d12_shared_placed_textures.enabled();
    ASSERT_EQ(frontend.m_has_staged_objects.load(), staged);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{texture}, {0}, {rtv}});
    const auto& barrier = layout::D3D12_RESOURCE_BARRIER[GetParam()];
    h->zero(kDesc, barrier.size);
    h->w32(kDesc + barrier.Type, D3D12_RESOURCE_BARRIER_TYPE_ALIASING);
    h->write_ptr(kDesc + barrier.Aliasing_pResourceAfter, texture);
    (void)h->com(list, GraphicsCommandListSlot::ResourceBarrier, {{1}, {kDesc}});
    const std::array<float, 4> green{0.0f, 1.0f, 0.0f, 1.0f};
    ASSERT_TRUE(h->memory.write_bytes(kDesc, reinterpret_cast<const u8*>(green.data()),
                                      sizeof(green)).is_ok());
    (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                 {{rtv}, {kDesc}, {0}, {0}});
    h->transition(list, texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_COPY_SOURCE);
    h->copy_to_footprint(list, out, texture, format, extent, extent);
    ASSERT_EQ(h->com(list, GraphicsCommandListSlot::Close, {}), S_OK);
    h->write_ptr(kArray, list);
    (void)h->com(queue, CommandQueueSlot::ExecuteCommandLists, {{1}, {kArray}});
    frontend.drain_submissions();
    EXPECT_EQ(frontend.m_has_staged_objects.load(), staged);
    ASSERT_EQ(h->com(queue, CommandQueueSlot::Signal, {{fence}, Harness::wide(1)}), S_OK);
    ASSERT_EQ(h->com(fence, FenceSlot::SetEventOnCompletion, {Harness::wide(1), {0}}), S_OK);
    const auto pixels = h->read_back(out, extent * 256u);
    ASSERT_EQ(pixels.size(), extent * 256u);
    for (u32 y = 0; y < extent; ++y) {
        for (u32 x = 0; x < extent; ++x) {
            u32 texel = 0;
            std::memcpy(&texel, pixels.data() + y * 256u + x * sizeof(u32), sizeof(texel));
            EXPECT_EQ(texel, 0xFF00FF00u);
        }
    }
    EXPECT_EQ(h->com(texture, ResourceSlot::Release, {}), 0u);
    EXPECT_EQ(h->com(heap, HeapSlot::Release, {}), 0u);
}


// VITREO_D3D12_PROFILE's per-stage binding path of each draw
// (stage{window lowered flat}) and its per-slot work (slots-lowered{view
// sampler}), from the declared shapes:
// - a shader model 5.0 stage of constant buffers alone binds flat;
// - a 5.0 stage that declares a view or a sampler binds slot by slot
//   (lowered), and each declared register its root signature supplies is
//   one slot a draw: the root CBV and the table's SRVs are view slots, the
//   table's samplers sampler slots (a draw whose sampler table and shader
//   match the previous draw's reuses those, so the draws alternate tables);
// - a 5.1 register a descriptor-table range covers reads the heap in place
//   (window) and is no lowered slot.
// The vertex shader (heapwin_vs_full at version 5.0) declares nothing.
TEST_P(D3D12MetalTest, PipelinePathIsReportedPerStage) {
    namespace fp = ::vitreo::graphics::frame_profile;
    using namespace sm5;
    constexpr u32 kDraws = 6;
    constexpr u32 kSrvs = 3;
    constexpr u32 kSamplers = 2;
    constexpr u32 width = 4;
    constexpr u32 format = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr GuestAddr view = kData + 0x17200;
    constexpr GuestAddr scissor = kData + 0x17240;
    const auto signature = [](const unsigned char* blob, usize size) {
        return std::pair<const unsigned char*, usize>{blob, size};
    };
    const auto [ps_in, ps_in_size] = signature(heapwin_ps_plain, sizeof(heapwin_ps_plain));
    // The shapes.
    std::vector<u32> vs_tokens = program_tokens(heapwin_vs_full, sizeof(heapwin_vs_full));
    ASSERT_FALSE(vs_tokens.empty());
    vs_tokens[0] = kVs50;
    const std::vector<u8> vs =
        shader(heapwin_vs_full, sizeof(heapwin_vs_full), heapwin_vs_full,
               sizeof(heapwin_vs_full), vs_tokens);
    std::vector<u8> flat_ps;
    {
        Program p(kPs50);
        p.global_flags_refactoring_allowed();
        p.dcl_constant_buffer(0, 1);
        p.dcl_output(0, 0xF);
        p.op(kMov, {dst(kOutput, 0, 0xF), cb(0, 0, kXyzw)});
        p.ret();
        flat_ps = shader(ps_in, ps_in_size, ps_in, ps_in_size, p.finish());
    }
    std::vector<u8> lowered_ps;
    {
        Program p(kPs50);
        p.global_flags_refactoring_allowed();
        p.dcl_constant_buffer(0, 1);
        for (u32 k = 0; k < kSamplers; ++k) p.dcl_sampler(k);
        for (u32 i = 0; i < kSrvs; ++i) p.dcl_texture2d(i);
        p.dcl_output(0, 0xF);
        p.dcl_temps(2);
        const Operand centre = imm4(fbits(0.5f), fbits(0.5f), 0, 0);
        p.sample(dst(kTemp, 0, 0xF), centre, 0, 0);
        for (u32 i = 1; i < kSrvs; ++i) {
            p.sample(dst(kTemp, 1, 0xF), centre, i, i % kSamplers);
            p.op(kAdd, {dst(kTemp, 0, 0xF), src(kTemp, 0, kXyzw), src(kTemp, 1, kXyzw)});
        }
        p.op(kAdd, {dst(kOutput, 0, 0xF), src(kTemp, 0, kXyzw), cb(0, 0, kXyzw)});
        p.ret();
        lowered_ps = shader(ps_in, ps_in_size, ps_in, ps_in_size, p.finish());
    }
    std::vector<u8> window_ps;
    {
        // Shader model 5.1: dcl_resource_texture2d T0[0:0], space 0;
        // ld r0, l(0, 0, 0, 0), T0[0]; mov o0, r0.
        Program p(kPs51);
        p.global_flags_refactoring_allowed();
        p.raw({opcode(kDclResource, 7, kDimTexture2D), 0x00307E46u, 0u, 0u, 0u, kReturnFloat4,
               0u});
        p.dcl_output(0, 0xF);
        p.dcl_temps(1);
        p.raw({opcode(kLd, 11), 0x001000F2u, 0u, 0x00004002u, 0u, 0u, 0u, 0u, 0x00207E46u, 0u,
               0u});
        p.op(kMov, {dst(kOutput, 0, 0xF), src(kTemp, 0, kXyzw)});
        p.ret();
        window_ps = shader(ps_in, ps_in_size, ps_in, ps_in_size, p.finish());
    }

    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    // Root signature: b0 a root CBV, t0-t2 a table, s0-s1 a table.
    RootParameter cbv;
    cbv.parameter_type = D3D12_ROOT_PARAMETER_TYPE_CBV;
    cbv.shader_visibility = D3D12_SHADER_VISIBILITY_PIXEL;
    RootParameter srvs;
    srvs.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    srvs.shader_visibility = D3D12_SHADER_VISIBILITY_PIXEL;
    RootDescriptorRange srv_range;
    srv_range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.num_descriptors = kSrvs;
    srvs.ranges = {srv_range};
    RootParameter samplers = srvs;
    samplers.ranges[0].range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    samplers.ranges[0].num_descriptors = kSamplers;
    RootSignatureDesc rs;
    rs.parameters = {cbv, srvs, samplers};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_NE(root, 0u);
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    const auto make_pso = [&](const std::vector<u8>& ps) {
        constexpr GuestAddr ps_at = kShader + 0x1000;
        EXPECT_TRUE(h->memory.write_bytes(kShader, vs.data(), vs.size()).is_ok());
        EXPECT_TRUE(h->memory.write_bytes(ps_at, ps.data(), ps.size()).is_ok());
        h->zero(kDesc, gl.size);
        h->write_ptr(kDesc + gl.pRootSignature, root);
        h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
        h->write_ptr(kDesc + gl.VS_BytecodeLength, vs.size());
        h->write_ptr(kDesc + gl.PS_pShaderBytecode, ps_at);
        h->write_ptr(kDesc + gl.PS_BytecodeLength, ps.size());
        h->w32(kDesc + gl.BlendState_RenderTarget + blend.RenderTargetWriteMask,
               D3D12_COLOR_WRITE_ENABLE_ALL);
        h->w32(kDesc + gl.SampleMask, ~0u);
        h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
        h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
        h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        h->w32(kDesc + gl.NumRenderTargets, 1);
        h->w32(kDesc + gl.RTVFormats, format);
        h->w32(kDesc + gl.SampleDesc_Count, 1);
        return h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
            {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
    };
    const GuestAddr flat_pso = make_pso(flat_ps);
    const GuestAddr lowered_pso = make_pso(lowered_ps);
    const GuestAddr window_pso = make_pso(window_ps);
    ASSERT_NE(flat_pso, 0u);
    ASSERT_NE(lowered_pso, 0u);
    ASSERT_NE(window_pso, 0u);

    const GuestAddr color = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_DIMENSION_TEXTURE2D, width, width,
        format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr rtv_heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const u64 rtv = h->cpu_start(rtv_heap);
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvs, true);
    const u64 heap_cpu = h->cpu_start(heap);
    const u64 increment = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                 {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    for (u32 i = 0; i < kSrvs; ++i) {
        const GuestAddr texture = h->resource(dev, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1,
            1, format, 0);
        (void)h->com(dev, DeviceSlot::CreateShaderResourceView,
                     {{texture}, {0}, {heap_cpu + i * increment}});
    }
    // Two sampler tables, alternated per draw.
    const GuestAddr sampler_heap =
        h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2 * kSamplers, true);
    const u64 sampler_cpu = h->cpu_start(sampler_heap);
    const u64 sampler_gpu = h->gpu_start(sampler_heap);
    const u64 sampler_increment = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                                         {{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER}});
    const auto& sl = layout::D3D12_SAMPLER_DESC[GetParam()];
    for (u32 k = 0; k < 2 * kSamplers; ++k) {
        h->zero(kDesc, sl.size);
        h->w32(kDesc + sl.Filter, k % 2 == 0 ? D3D12_FILTER_MIN_MAG_MIP_POINT
                                             : D3D12_FILTER_MIN_MAG_MIP_LINEAR);
        h->w32(kDesc + sl.AddressU, D3D12_TEXTURE_ADDRESS_MODE_CLAMP + k / 2);
        h->w32(kDesc + sl.AddressV, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        h->w32(kDesc + sl.AddressW, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        h->w32(kDesc + sl.MaxAnisotropy, 1);
        h->w32(kDesc + sl.MaxLOD, std::bit_cast<u32>(1000.0f));
        (void)h->com(dev, DeviceSlot::CreateSampler,
                     {{kDesc}, {sampler_cpu + k * sampler_increment}});
    }
    const GuestAddr constants = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    h->zero(view, vp.size);
    h->w32(view + vp.Width, std::bit_cast<u32>(static_cast<float>(width)));
    h->w32(view + vp.Height, std::bit_cast<u32>(static_cast<float>(width)));
    h->w32(view + vp.MaxDepth, std::bit_cast<u32>(1.0f));
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->zero(scissor, rect.size);
    h->w32(scissor + rect.right, width);
    h->w32(scissor + rect.bottom, width);

    const bool profile_was_on = fp::enabled();
    fp::set_enabled_for_testing(true);
    const auto run = [&](GuestAddr pso) {
        const GuestAddr list = h->list(dev, pso);
        h->write_ptr(kArray, heap);
        h->write_ptr(kArray + h->ptr_size(), sampler_heap);
        h->write_ptr(kArray + 0x20, rtv);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{2}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootConstantBufferView,
                     {{0}, Harness::wide(h->gpu_va(constants))});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                     {{1}, Harness::wide(h->gpu_start(heap))});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {view}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {scissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kArray + 0x20}, {0}, {0}});
        for (u32 d = 0; d < kDraws; ++d) {
            (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                         {{2}, Harness::wide(sampler_gpu + (d % 2) * kSamplers *
                                                               sampler_increment)});
            (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{3}, {1}, {0}, {0}});
        }
        (void)fp::take();
        h->run(dev, queue, list);
        return fp::take();
    };
    struct Expected {
        const char* name;
        GuestAddr pso;
        u64 window, lowered, flat, view_slots, sampler_slots;
    };
    const Expected cases[] = {
        {"flat", flat_pso, 0, 0, 2 * kDraws, 0, 0},
        {"lowered", lowered_pso, 0, kDraws, kDraws, (kSrvs + 1) * kDraws, kSamplers * kDraws},
        {"window", window_pso, kDraws, 0, kDraws, 0, 0},
    };
    for (const Expected& e : cases) {
        SCOPED_TRACE(e.name);
        const fp::Snapshot snap = run(e.pso);
        const auto counter = [&](fp::Counter c) {
            return snap.counters[static_cast<usize>(c)];
        };
        EXPECT_EQ(counter(fp::Counter::Draws), kDraws);
        EXPECT_EQ(counter(fp::Counter::StageWindowDraws), e.window);
        EXPECT_EQ(counter(fp::Counter::StageLoweredDraws), e.lowered);
        EXPECT_EQ(counter(fp::Counter::StageFlatDraws), e.flat);
        EXPECT_EQ(counter(fp::Counter::ViewSlotsLowered), e.view_slots);
        EXPECT_EQ(counter(fp::Counter::SamplerSlotsLowered), e.sampler_slots);
    }
    fp::set_enabled_for_testing(profile_was_on);
}

}  // namespace

// --- RecordingPool (VITREO_D3D12_RECORDING_POOL) -----------------------------

// A recording's storage is reused only after its last reference (an
// execution still in flight) is gone. Its commands go with that reference
// (CommandStore: their memory is shared); the allocator's Reset clears the rest.
TEST(D3D12RecordingPool, ReusesStorageOnlyAfterTheLastReference) {
    auto pool = std::make_shared<RecordingPool>();
    std::shared_ptr<Recording> rec = take_recording(pool);
    Recording* const first = rec.get();
    for (u32 i = 0; i < 5000; ++i) rec->commands.emplace_back(cmd::SetTopology{i});
    rec->type = 2;
    rec->has_dispatch = true;
    rec->initial_pso = 0x1234;
    std::shared_ptr<const Recording> in_flight = rec;  // ExecuteCommandLists
    rec.reset();                                       // list Reset
    std::shared_ptr<Recording> other = take_recording(pool);
    EXPECT_NE(other.get(), first) << "reused while an execution holds it";
    EXPECT_EQ(in_flight->commands.size(), 5000u);
    EXPECT_EQ(std::get<cmd::SetTopology>(in_flight->commands[4999]).topology, 4999u);
    in_flight.reset();  // replay done: back to the pool, without its commands
    {
        std::lock_guard lock(pool->mutex);
        ASSERT_EQ(pool->free.size(), 1u);
        EXPECT_EQ(pool->free[0], first);
        EXPECT_TRUE(first->dirty);
        EXPECT_EQ(first->commands.capacity_bytes(), 0u);
    }
    reset_recording_pool(*pool);  // allocator Reset clears it
    EXPECT_FALSE(first->dirty);
    EXPECT_TRUE(first->commands.empty());
    std::shared_ptr<Recording> again = take_recording(pool);
    ASSERT_EQ(again.get(), first);
    EXPECT_TRUE(again->commands.empty());
    EXPECT_EQ(again->type, 0u);
    EXPECT_FALSE(again->has_dispatch);
    EXPECT_EQ(again->initial_pso, 0u);
    EXPECT_EQ(again->translated, nullptr);
    EXPECT_FALSE(again->pooled);
}

// Without an allocator Reset the take clears it; the pool is bounded by
// 2x its decaying high-water mark, and no command storage stays with it.
TEST(D3D12RecordingPool, TrimsToItsRecentHighWaterMark) {
    auto pool = std::make_shared<RecordingPool>();
    {
        std::vector<std::shared_ptr<Recording>> burst;
        for (int i = 0; i < 50; ++i) burst.push_back(take_recording(pool));
        for (u32 i = 0; i < 100000; ++i) burst.front()->commands.emplace_back(cmd::SetTopology{i});
    }
    reset_recording_pool(*pool);
    {
        std::lock_guard lock(pool->mutex);
        EXPECT_EQ(pool->high_water, 50u);
        EXPECT_EQ(pool->free.size(), 50u);
    }
    // One list per period from now on: the mark decays and the pool shrinks.
    for (int period = 0; period < 60; ++period) {
        std::shared_ptr<Recording> one = take_recording(pool);
        EXPECT_TRUE(one->commands.empty());
        for (u32 i = 0; i < 10; ++i) one->commands.emplace_back(cmd::SetTopology{i});
        one.reset();
        reset_recording_pool(*pool);
        std::lock_guard lock(pool->mutex);
        EXPECT_LE(pool->free.size(),
                  std::max<usize>(2, usize{pool->high_water} * RecordingPool::kTrimFactor));
    }
    std::lock_guard lock(pool->mutex);
    EXPECT_EQ(pool->high_water, 1u);
    EXPECT_LE(pool->free.size(), 2u);
    for (const Recording* r : pool->free) EXPECT_EQ(r->commands.capacity_bytes(), 0u);
}

// The allocator goes away with recordings still referenced: they are freed
// when released, and a pool that is never Reset stays under its hard cap.
TEST(D3D12RecordingPool, ClosedPoolFreesAndNeverResetPoolIsCapped) {
    auto pool = std::make_shared<RecordingPool>();
    std::shared_ptr<Recording> live = take_recording(pool);
    { auto parked = take_recording(pool); }
    close_recording_pool(*pool);
    live.reset();
    {
        std::lock_guard lock(pool->mutex);
        EXPECT_TRUE(pool->free.empty());
    }
    auto capped = std::make_shared<RecordingPool>();
    {
        std::vector<std::shared_ptr<Recording>> many;
        for (usize i = 0; i < RecordingPool::kHardCap + 40; ++i)
            many.push_back(take_recording(capped));
    }
    std::lock_guard lock(capped->mutex);
    EXPECT_EQ(capped->free.size(), RecordingPool::kHardCap);
}

// Returns from a "replay" thread race allocator Resets and takes on the
// recording thread; every recording handed out is unshared and clean.
TEST(D3D12RecordingPool, ReturnsFromAnotherThreadRaceResetsSafely) {
    auto pool = std::make_shared<RecordingPool>();
    std::mutex handoff_mutex;
    std::vector<std::shared_ptr<const Recording>> handoff;
    std::atomic<bool> done{false};
    std::thread replay([&] {
        while (!done.load() || !handoff.empty()) {
            std::vector<std::shared_ptr<const Recording>> batch;
            {
                std::lock_guard lock(handoff_mutex);
                batch.swap(handoff);
            }
            batch.clear();  // last reference on this thread
            std::this_thread::yield();
        }
    });
    for (int frame = 0; frame < 3000; ++frame) {
        for (int l = 0; l < 6; ++l) {
            std::shared_ptr<Recording> rec = take_recording(pool);
            ASSERT_EQ(rec.use_count(), 1);
            ASSERT_TRUE(rec->commands.empty());
            ASSERT_EQ(rec->translated, nullptr);
            for (int c = 0; c < 20 + l; ++c) rec->commands.emplace_back(cmd::SetTopology{u32(c)});
            std::lock_guard lock(handoff_mutex);
            handoff.push_back(std::move(rec));
        }
        if (frame % 3 == 0) reset_recording_pool(*pool);
    }
    done = true;
    replay.join();
    std::lock_guard lock(pool->mutex);
    EXPECT_LE(pool->free.size(), RecordingPool::kHardCap);
}

// Tessellated draws share one render pass: their expansion (vertex capture,
// hull, tessellator, domain) is recorded before it opens
// (Replayer::hoist_window), so a run of them does not store and reload every
// attachment per draw. Each draw must still read its own state: its vertex
// buffer, its tessellation factors (root constants; 0 culls the patch), and
// vertices a copy inside the run rewrites after its barrier.
// VITREO_D3D12_TESS_BENCH=<frames> draws 40 dense draws at 2560x1440 instead.
TEST_P(D3D12MetalTest, TessellatedDrawsShareTheirRenderPass) {
    const char* bench_text = std::getenv("VITREO_D3D12_TESS_BENCH");
    const int bench = bench_text ? std::clamp(std::atoi(bench_text), 0, 200) : 0;
    const u32 width = bench ? 2560u : 64u;
    const u32 height = bench ? 1440u : 4u;
    const u32 draws = bench ? 40u : 16u;
    const u32 patches = bench ? 512u : 2u;
    const u32 row = (width * 4u + 255u) & ~255u;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);

    RootSignatureDesc rs;
    rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    RootParameter constants;
    constants.parameter_type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.num_32bit_values = 8;
    constants.shader_visibility = D3D12_SHADER_VISIBILITY_HULL;
    rs.parameters = {constants};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));

    constexpr GuestAddr kStages = kShader;
    constexpr GuestAddr kNames = kData + 0x1A000;
    constexpr GuestAddr kElements = kData + 0x1A100;
    constexpr GuestAddr kView = kData + 0x1A500;
    constexpr GuestAddr kScissor = kData + 0x1A540;
    constexpr GuestAddr kVb = kData + 0x1A580;
    constexpr GuestAddr kIb = kData + 0x1A5C0;
    constexpr GuestAddr kRtvSlot = kData + 0x1A5E0;
    constexpr GuestAddr kClear = kData + 0x1A600;
    constexpr GuestAddr kFactors = kData + 0x1A640;
    const auto put = [&](GuestAddr at, const void* data, usize bytes) {
        ASSERT_TRUE(h->memory.write_bytes(at, static_cast<const u8*>(data), bytes).is_ok());
    };
    put(kNames, "POSITION", 9);
    put(kNames + 16, "COLOR", 6);
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
    h->zero(kElements, static_cast<usize>(il.size) * 2);
    for (u32 index = 0; index < 2; ++index) {
        const GuestAddr at = kElements + static_cast<GuestAddr>(il.size) * index;
        h->write_ptr(at + il.SemanticName, kNames + index * 16u);
        h->w32(at + il.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
        h->w32(at + il.AlignedByteOffset, index * 16u);
        h->w32(at + il.InputSlotClass, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA);
    }
    const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
    const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
    h->zero(kDesc, gl.size);
    h->write_ptr(kDesc + gl.pRootSignature, root);
    GuestAddr at = kStages;
    const auto stage = [&](u32 pointer, u32 length, const unsigned char* code, usize bytes) {
        put(at, code, bytes);
        h->write_ptr(kDesc + pointer, at);
        h->write_ptr(kDesc + length, bytes);
        at += (bytes + 255u) & ~usize{255};
    };
    stage(gl.VS_pShaderBytecode, gl.VS_BytecodeLength, fl111::tess_vs_cp, sizeof(fl111::tess_vs_cp));
    stage(gl.HS_pShaderBytecode, gl.HS_BytecodeLength, fl111::tess_hs_tri, sizeof(fl111::tess_hs_tri));
    stage(gl.DS_pShaderBytecode, gl.DS_BytecodeLength, fl111::tess_ds_tri, sizeof(fl111::tess_ds_tri));
    stage(gl.PS_pShaderBytecode, gl.PS_BytecodeLength, sysval::sv_ps_green,
          sizeof(sysval::sv_ps_green));
    const GuestAddr rt0 = kDesc + gl.BlendState_RenderTarget;
    h->w32(rt0 + blend.SrcBlend, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlend, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
    h->w32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
    h->w32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
    h->w32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
    h->w32(kDesc + gl.SampleMask, 0xFFFFFFFFu);
    h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
    h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
    h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1);
    h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
    h->w32(kDesc + gl.InputLayout_NumElements, 2);
    h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH);
    h->w32(kDesc + gl.NumRenderTargets, 1);
    h->w32(kDesc + gl.RTVFormats, DXGI_FORMAT_R8G8B8A8_UNORM);
    h->w32(kDesc + gl.SampleDesc_Count, 1);
    ASSERT_EQ(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
                     {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}), S_OK);
    const GuestAddr pso = h->read_ptr(kOut);

    // Draw d fills column d of a grid of `draws` columns with a quad of two
    // patches (the benchmark: `patches` patches, in strips of the column).
    const u32 quads = patches / 2u;
    std::vector<float> vertices;
    const auto quad = [&](float x0, float x1, float y0, float y1) {
        for (u32 corner = 0; corner < 4; ++corner) {
            const float v[8] = {(corner & 1u) ? x1 : x0, (corner & 2u) ? y1 : y0, 0.5f, 1.f,
                                1.f, 1.f, 1.f, 1.f};
            vertices.insert(vertices.end(), v, v + 8);
        }
    };
    const auto column = [&](u32 d, float& x0, float& x1) {
        x0 = -1.f + 2.f * static_cast<float>(d) / static_cast<float>(draws);
        x1 = -1.f + 2.f * static_cast<float>(d + 1) / static_cast<float>(draws);
    };
    for (u32 d = 0; d < draws; ++d) {
        float x0 = 0, x1 = 0;
        column(d, x0, x1);
        for (u32 q = 0; q < quads; ++q) {
            quad(x0, x1, -1.f + 2.f * static_cast<float>(q) / static_cast<float>(quads),
                 -1.f + 2.f * static_cast<float>(q + 1) / static_cast<float>(quads));
        }
    }
    std::vector<u16> indices;
    for (u32 q = 0; q < quads; ++q) {
        for (const u32 i : {0u, 1u, 2u, 2u, 1u, 3u}) indices.push_back(static_cast<u16>(q * 4u + i));
    }
    const auto upload = [&](const void* data, usize bytes) {
        const GuestAddr b = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                      D3D12_RESOURCE_STATE_GENERIC_READ, bytes);
        EXPECT_EQ(h->com(b, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        EXPECT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2), static_cast<const u8*>(data), bytes)
                        .is_ok());
        return b;
    };
    const usize vertex_bytes = vertices.size() * sizeof(float);
    const u64 draw_bytes = vertex_bytes / draws;
    const GuestAddr source = upload(vertices.data(), vertex_bytes);
    const GuestAddr index_source = upload(indices.data(), indices.size() * sizeof(u16));
    // The GPU's own copies: indexes the CPU cannot read are assembled there.
    const GuestAddr vbuf = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                     D3D12_RESOURCE_STATE_COPY_DEST, vertex_bytes);
    const GuestAddr ibuf = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
                                     indices.size() * sizeof(u16));
    {
        const GuestAddr list = h->list(dev);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{vbuf}, {0, true}, {source}, {0, true}, {vertex_bytes, true}});
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{ibuf}, {0, true}, {index_source}, {0, true},
                      {indices.size() * sizeof(u16), true}});
        h->transition(list, vbuf, D3D12_RESOURCE_STATE_COPY_DEST,
                      D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        h->transition(list, ibuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        h->run(dev, queue, list);
    }
    const auto& ib = layout::D3D12_INDEX_BUFFER_VIEW[GetParam()];
    h->w64(kIb + ib.BufferLocation, h->gpu_va(ibuf));
    h->w32(kIb + ib.SizeInBytes, static_cast<u32>(indices.size() * sizeof(u16)));
    h->w32(kIb + ib.Format, DXGI_FORMAT_R16_UINT);

    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    h->w32(kView + vp.Width, std::bit_cast<u32>(static_cast<float>(width)));
    h->w32(kView + vp.Height, std::bit_cast<u32>(static_cast<float>(height)));
    h->w32(kView + vp.MaxDepth, std::bit_cast<u32>(1.f));
    const auto& rect = layout::D3D12_RECT[GetParam()];
    h->w32(kScissor + rect.right, width);
    h->w32(kScissor + rect.bottom, height);
    const float clear_rgba[4] = {0.f, 0.f, 0.f, 1.f};
    put(kClear, clear_rgba, sizeof(clear_rgba));
    const GuestAddr color = h->resource(
        dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const GuestAddr color_out = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST, u64{row} * height);
    const u64 rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false));
    (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
    h->write_ptr(kRtvSlot, rtv);

    const auto culled = [&](u32 d) { return d % 5u == 3u; };
    constexpr u32 kRewritten = 9;  // this draw's vertices come from draw 0's
    const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];
    const auto frame = [&](bool rewrite) {
        const GuestAddr list = h->list(dev, pso);
        (void)h->com(list, GraphicsCommandListSlot::ClearRenderTargetView,
                     {{rtv}, {kClear}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kScissor}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets,
                     {{1}, {kRtvSlot}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::IASetIndexBuffer, {{kIb}});
        for (u32 d = 0; d < draws; ++d) {
            if (rewrite && d == kRewritten) {
                h->transition(list, vbuf, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                              D3D12_RESOURCE_STATE_COPY_DEST);
                (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                             {{vbuf}, {draw_bytes * d, true}, {source}, {0, true}, {draw_bytes, true}});
                h->transition(list, vbuf, D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            }
            const float f = culled(d) ? 0.f : bench ? 4.f : static_cast<float>(1u + d % 7u);
            const float factors[8] = {f, f, f, 0.f, f, 0.f, 0.f, 0.f};
            put(kFactors, factors, sizeof(factors));
            (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRoot32BitConstants,
                         {{0}, {8}, {kFactors}, {0}});
            h->w64(kVb + vb.BufferLocation, h->gpu_va(vbuf) + draw_bytes * d);
            h->w32(kVb + vb.SizeInBytes, static_cast<u32>(draw_bytes));
            h->w32(kVb + vb.StrideInBytes, 32);
            (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVb}});
            (void)h->com(list, GraphicsCommandListSlot::DrawIndexedInstanced,
                         {{static_cast<u32>(indices.size())}, {1}, {0}, {0}, {0}});
        }
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, color_out, color, DXGI_FORMAT_R8G8B8A8_UNORM, width, height,
                             0, row);
        h->transition(list, color, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        h->run(dev, queue, list);
    };
    auto& stream = ::vitreo::graphics::MetalSubmitQueue::instance();
    const u64 before = stream.begin_passes_encoded();
    const auto began = std::chrono::steady_clock::now();
    const int frames = std::max(bench, 1);
    for (int i = 0; i < frames; ++i) frame(false);
    const u64 passes = stream.begin_passes_encoded() - before;
    if (bench) {
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - began).count();
        std::fprintf(stderr, "tess bench: %.2f ms a frame, %.1f passes a frame\n",
                     ms / frames, static_cast<double>(passes) / frames);
    }
    const auto check = [&](bool rewritten) {
        const std::vector<u8> pixels = h->read_back(color_out, usize{row} * height);
        for (u32 d = 0; d < draws; ++d) {
            // Draw 0's column is filled either way; the rewritten draw then
            // covers that column again and leaves its own empty.
            const bool filled = !culled(d) && !(rewritten && d == kRewritten);
            const u32 x = (2u * d + 1u) * width / (2u * draws);
            u32 pixel = 0;
            std::memcpy(&pixel, pixels.data() + usize{row} * (height / 2u) + x * 4u, 4);
            EXPECT_EQ(pixel, filled ? 0xFF00FF00u : 0xFF000000u) << "draw " << d;
        }
    };
    check(false);
    // One pass draws them all; the captures ahead of it, onto their own
    // target, share theirs or not by the queue's merging rules.
    if (!bench) {
        EXPECT_LE(passes, draws + 2u);
        frame(true);
        check(true);
        // And with every list translated when it executes, not at Close.
        h->manager->frontend().m_close_translate_off = true;
        frame(false);
        check(true);  // the vertices stay rewritten
        frame(true);
        check(true);
        // Their control blocks serve the next frame's draws.
        Frontend& frontend = h->manager->frontend();
        ASSERT_TRUE(frontend.m_backend.wait_idle());
        const usize blocks = frontend.m_lowered_small.size();
        EXPECT_GE(blocks, usize{draws});
        frame(true);
        check(true);
        EXPECT_EQ(frontend.m_lowered_small.size(), blocks);
    }
}

// Frontend::take_lowered_small: a block returned is handed out again only
// after the generation recording then has completed, with nothing left of
// what it held.
TEST_P(D3D12MetalTest, LoweredControlBlocksAreReusedOnceTheirWorkIsDone) {
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    Frontend& frontend = h->manager->frontend();
    const GuestAddr target = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                       D3D12_RESOURCE_STATE_COPY_DEST, 256);
    const GuestAddr source = h->buffer(dev, D3D12_HEAP_TYPE_DEFAULT,
                                       D3D12_RESOURCE_STATE_COPY_SOURCE, 256);
    const auto submit = [&] {
        const GuestAddr list = h->list(dev);
        (void)h->com(list, GraphicsCommandListSlot::CopyBufferRegion,
                     {{target}, Harness::wide(0), {source}, Harness::wide(0), Harness::wide(256)});
        h->run(dev, queue, list);
        ASSERT_TRUE(frontend.m_backend.wait_idle());
    };
    std::array<u32, 64> words{};
    words.fill(0xA5A5A5A5u);
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>> blocks;
    blocks.push_back(frontend.take_lowered_small(words.data(), sizeof(words)));
    ASSERT_NE(blocks.back(), nullptr);
    const auto* const first = blocks.back().get();
    frontend.return_lowered_small(blocks);
    EXPECT_TRUE(blocks.empty());
    // Work being recorded may still name it.
    blocks.push_back(frontend.take_lowered_small(nullptr, 0));
    ASSERT_NE(blocks.back(), nullptr);
    EXPECT_NE(blocks.back().get(), first);
    submit();
    const std::array<u32, 2> two{1u, 2u};
    blocks.push_back(frontend.take_lowered_small(two.data(), sizeof(two)));
    ASSERT_NE(blocks.back(), nullptr);
    EXPECT_EQ(blocks.back().get(), first);
    std::array<u32, 64> held{};
    ASSERT_TRUE(blocks.back()->read(0, held.data(), sizeof(held)));
    std::array<u32, 64> expected{};
    expected[0] = 1u;
    expected[1] = 2u;
    EXPECT_EQ(held, expected);
    frontend.return_lowered_small(blocks);
    // More than a block holds.
    EXPECT_EQ(frontend.take_lowered_small(words.data(), Frontend::kLoweredSmallBytes + 1), nullptr);
}

// An input element whose storage type is not the shader input's own (Learn,
// D3D12_INPUT_ELEMENT_DESC: the element's Format decides how the bytes are
// read) draws with every resource the pipeline's root signature binds: here a
// skinned vertex, its bones in a constant buffer of an unbounded table.
TEST_P(D3D12MetalTest, ConvertedVertexInputKeepsTheRootSignatureBindings) {
    constexpr GuestAddr kPs = kShader + 0x1000;
    constexpr GuestAddr kNames = kData + 0x17000;
    constexpr GuestAddr kElements = kData + 0x17020;
    constexpr GuestAddr kVb = kData + 0x17080;
    constexpr GuestAddr kView = kData + 0x170A0;
    constexpr GuestAddr kRect = kData + 0x170C0;
    constexpr GuestAddr kRtv = kData + 0x170E0;
    constexpr u32 kFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
    constexpr u32 kExtent = 4;
    constexpr u32 kPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr u32 kSlot = 5;
    const GuestAddr dev = h->device();
    const GuestAddr queue = h->queue(dev);
    RootSignatureDesc desc;
    desc.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    RootDescriptorRange range;
    range.range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    range.num_descriptors = UINT32_MAX;
    range.register_space = 3;
    RootParameter table;
    table.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.ranges = {range};
    RootParameter pick;
    pick.parameter_type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    pick.shader_register = 1;
    pick.num_32bit_values = 1;
    desc.parameters = {table, pick};
    std::vector<u8> blob;
    std::string error;
    ASSERT_EQ(serialize_root_signature(desc, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
        << error;
    ASSERT_TRUE(h->memory.write_bytes(kBlob, blob.data(), blob.size()).is_ok());
    const GuestAddr root = h->made(h->com(dev, DeviceSlot::CreateRootSignature,
        {{0}, {kBlob}, {blob.size()}, {h->iid(IID_ID3D12ROOTSIGNATURE)}, {kOut}}));
    ASSERT_TRUE(h->memory.write_bytes(kShader, typed_input_vs, sizeof(typed_input_vs)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kPs, typed_input_ps, sizeof(typed_input_ps)).is_ok());
    ASSERT_TRUE(h->memory.write_bytes(kNames, reinterpret_cast<const u8*>("POSITION\0BLENDINDICES"),
                                      22).is_ok());

    struct Vertex {
        float x, y;
        u32 bones;
    };
    const auto upload = [&](const void* data, usize bytes) {
        const GuestAddr buffer = h->buffer(dev, D3D12_HEAP_TYPE_UPLOAD,
                                           D3D12_RESOURCE_STATE_GENERIC_READ, bytes);
        EXPECT_EQ(h->com(buffer, ResourceSlot::Map, {{0}, {0}, {kOut2}}), S_OK);
        EXPECT_TRUE(h->memory.write_bytes(h->read_ptr(kOut2), static_cast<const u8*>(data), bytes)
                        .is_ok());
        (void)h->com(buffer, ResourceSlot::Unmap, {{0}, {0}});
        return buffer;
    };
    std::array<float, 64> bones{};
    for (u32 c = 0; c < 4; ++c) {
        bones[c] = 1000.f;
        bones[4 + c] = static_cast<float>(c + 1);
        bones[8 + c] = static_cast<float>(10 * (c + 1));
    }
    const GuestAddr bones_buffer = upload(bones.data(), sizeof(bones));
    const GuestAddr heap = h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16u, true);
    const u64 stride = h->com(dev, DeviceSlot::GetDescriptorHandleIncrementSize,
                              {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}});
    const auto& cv = layout::D3D12_CONSTANT_BUFFER_VIEW_DESC[GetParam()];
    h->zero(kDesc2, cv.size);
    h->w64(kDesc2 + cv.BufferLocation, h->gpu_va(bones_buffer));
    h->w32(kDesc2 + cv.SizeInBytes, 256u);
    (void)h->com(dev, DeviceSlot::CreateConstantBufferView,
                 {{kDesc2}, {h->cpu_start(heap) + kSlot * stride}});

    const auto& vp = layout::D3D12_VIEWPORT[GetParam()];
    h->w32(kView + vp.Width, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + vp.Height, std::bit_cast<u32>(float{kExtent}));
    h->w32(kView + vp.MaxDepth, std::bit_cast<u32>(1.f));
    const auto& rc = layout::D3D12_RECT[GetParam()];
    h->w32(kRect + rc.right, kExtent);
    h->w32(kRect + rc.bottom, kExtent);
    const GuestAddr readback = h->buffer(dev, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, kPitch * kExtent);
    const u64 rtv = h->cpu_start(h->heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false));
    h->write_ptr(kRtv, rtv);

    struct Case {
        u32 format;
        u32 bones;  // indexes 2 and 1
    };
    for (const Case& test : {Case{DXGI_FORMAT_R8G8B8A8_UINT, 0x00000102u},
                             Case{DXGI_FORMAT_R8G8B8A8_SINT, 0x00000102u},
                             Case{DXGI_FORMAT_R10G10B10A2_UINT, (1u << 10) | 2u}}) {
        SCOPED_TRACE(test.format);
        const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[GetParam()];
        h->zero(kElements, static_cast<usize>(il.size) * 2u);
        h->write_ptr(kElements + il.SemanticName, kNames);
        h->w32(kElements + il.Format, DXGI_FORMAT_R32G32_FLOAT);
        h->write_ptr(kElements + il.size + il.SemanticName, kNames + 9);
        h->w32(kElements + il.size + il.Format, test.format);
        h->w32(kElements + il.size + il.AlignedByteOffset, 8);
        const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[GetParam()];
        const auto& bt = layout::D3D12_RENDER_TARGET_BLEND_DESC[GetParam()];
        h->zero(kDesc, gl.size);
        h->write_ptr(kDesc + gl.pRootSignature, root);
        h->write_ptr(kDesc + gl.VS_pShaderBytecode, kShader);
        h->write_ptr(kDesc + gl.VS_BytecodeLength, sizeof(typed_input_vs));
        h->write_ptr(kDesc + gl.PS_pShaderBytecode, kPs);
        h->write_ptr(kDesc + gl.PS_BytecodeLength, sizeof(typed_input_ps));
        h->write_ptr(kDesc + gl.InputLayout_pInputElementDescs, kElements);
        h->w32(kDesc + gl.InputLayout_NumElements, 2u);
        h->w32(kDesc + gl.BlendState_RenderTarget + bt.RenderTargetWriteMask,
               D3D12_COLOR_WRITE_ENABLE_ALL);
        h->w32(kDesc + gl.SampleMask, UINT32_MAX);
        h->w32(kDesc + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
        h->w32(kDesc + gl.RasterizerState_CullMode, D3D12_CULL_MODE_NONE);
        h->w32(kDesc + gl.RasterizerState_DepthClipEnable, 1u);
        h->w32(kDesc + gl.PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        h->w32(kDesc + gl.NumRenderTargets, 1u);
        h->w32(kDesc + gl.RTVFormats, kFormat);
        h->w32(kDesc + gl.SampleDesc_Count, 1u);
        const GuestAddr pso = h->made(h->com(dev, DeviceSlot::CreateGraphicsPipelineState,
            {{kDesc}, {h->iid(IID_ID3D12PIPELINESTATE)}, {kOut}}));
        ASSERT_NE(pso, 0u);
        const Vertex triangle[3] = {
            {-1.f, -1.f, test.bones}, {-1.f, 3.f, test.bones}, {3.f, -1.f, test.bones}};
        const auto& vb = layout::D3D12_VERTEX_BUFFER_VIEW[GetParam()];
        h->w64(kVb + vb.BufferLocation, h->gpu_va(upload(triangle, sizeof(triangle))));
        h->w32(kVb + vb.SizeInBytes, sizeof(triangle));
        h->w32(kVb + vb.StrideInBytes, sizeof(Vertex));
        const GuestAddr color = h->resource(
            dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, kExtent, kExtent, kFormat,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        (void)h->com(dev, DeviceSlot::CreateRenderTargetView, {{color}, {0}, {rtv}});
        const GuestAddr list = h->list(dev, pso);
        h->write_ptr(kArray, heap);
        (void)h->com(list, GraphicsCommandListSlot::SetDescriptorHeaps, {{1}, {kArray}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootSignature, {{root}});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRootDescriptorTable,
                     {{0}, Harness::wide(h->gpu_start(heap))});
        (void)h->com(list, GraphicsCommandListSlot::SetGraphicsRoot32BitConstant,
                     {{1}, {kSlot}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::IASetPrimitiveTopology,
                     {{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
        (void)h->com(list, GraphicsCommandListSlot::IASetVertexBuffers, {{0}, {1}, {kVb}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetViewports, {{1}, {kView}});
        (void)h->com(list, GraphicsCommandListSlot::RSSetScissorRects, {{1}, {kRect}});
        (void)h->com(list, GraphicsCommandListSlot::OMSetRenderTargets, {{1}, {kRtv}, {0}, {0}});
        (void)h->com(list, GraphicsCommandListSlot::DrawInstanced, {{3}, {1}, {0}, {0}});
        h->transition(list, color, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        h->copy_to_footprint(list, readback, color, kFormat, kExtent, kExtent);
        h->run(dev, queue, list);
        const auto pixels = h->read_back(readback, kPitch * kExtent);
        std::array<float, 4> pixel{};
        std::memcpy(pixel.data(), pixels.data() + kPitch * 2u + sizeof(pixel) * 2u, sizeof(pixel));
        EXPECT_EQ(pixel, (std::array<float, 4>{11.f, 22.f, 33.f, 44.f}));
    }
}

}  // namespace vitreo::winapi
