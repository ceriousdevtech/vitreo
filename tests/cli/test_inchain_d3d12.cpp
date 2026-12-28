// SPDX-License-Identifier: LGPL-2.1-only
//
// ID3D12GraphicsCommandList and ID3D12Device methods called by translated
// guest code through the objects' own vtables, as a renderer's recording
// threads call them:
//   VITREO_CROSSING_BENCH=1 vitreo_integration_tests --gtest_filter=InChainD3D12Test.*
// also measures what one such call costs its thread.

#include <gtest/gtest.h>

#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/metal/metal_device.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/thunk_inchain.hpp"
#include "runtime/process/runtime_context.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/graphics/d3d12/d3d12.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/kernel32/process/process.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

using namespace vitreo;
using namespace vitreo::cli;
using namespace vitreo::winapi;
using namespace vitreo::winapi::d3d12;
using vitreo::cpu::jit::JitCompiler;

namespace {

constexpr GuestAddr kBase = 0x80000;
constexpr usize kBytes = 0x80000;
constexpr GuestAddr kCode = 0x81000;    // up to kTeb
constexpr GuestAddr kTeb = 0xC0000;
constexpr GuestAddr kData = 0xC4000;
constexpr GuestAddr kIid = kData, kOut = kData + 0x40, kOut2 = kData + 0x80;
constexpr GuestAddr kDesc = kData + 0x100, kDesc2 = kData + 0x200;
constexpr GuestAddr kArgs = kData + 0x1000;  // what the guest's calls point at
constexpr GuestAddr kHostStack = kBase + kBytes - 0x4000;
constexpr GuestAddr kGuestStack = kBase + kBytes - 0x1000;
constexpr GuestAddr kThunks = 0x70000000;

using List = GraphicsCommandListSlot;

struct Arg {
    u64 value;
    bool wide{false};  ///< a UINT64: two stack slots on x86
};
[[nodiscard]] Arg wide(u64 value) { return {value, true}; }

struct GuestCall {
    GuestAddr object;
    usize slot;
    std::vector<Arg> args;
    bool guest_fp{false};  ///< an addsd before the call
};

/// A process's D3D12 with its method thunks in guest memory, and guest
/// programs of method calls run through the execution loop.
class GuestD3D12 {
public:
    explicit GuestD3D12(bool is64) : m_is64(is64), m_registry(kThunks) {
        const usize window = is64 ? usize{1} << 40 : usize{1} << 32;
        EXPECT_TRUE(memory.enable_linear_reservation(window));
        if (is64) EXPECT_TRUE(memory.enable_linear_hardware_protection());
        EXPECT_TRUE(m_faults.acquire(memory.linear_base(), memory.linear_size()));
        EXPECT_TRUE(memory.map_region(kBase, kBytes, MemoryProtection::ReadWrite).is_ok());
        manager = std::make_unique<D3D12Manager>(memory, is64,
                                                 ::vitreo::graphics::MetalDevice::instance());
        m_exports = create_d3d12_thunks(*manager);
        for (const ExportEntry& entry : m_exports.entries) m_by_name[entry.name] = &entry;
        EXPECT_TRUE(m_registry.register_dll("d3d12.dll", create_d3d12_thunks(*manager)).is_ok());
        map_thunks();
        D3D12Manager::MethodThunks thunks{};
        const auto fill = [&](const char* interface_name, auto& table) {
            for (usize slot = 0; slot < table.size(); ++slot) {
                const std::string name = d3d12_method_export_name(interface_name, slot);
                table[slot] = m_registry.get_thunk_address("d3d12.dll", name).value();
                m_by_thunk[table[slot]] = name;
            }
        };
        for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
            thunks.tables[table].resize(INTERFACE_TABLES[table].method_count);
            fill(INTERFACE_TABLES[table].export_name, thunks.tables[table]);
        }
        fill("Blob", thunks.blob);
        fill("RootSignatureDeserializer", thunks.root_signature_deserializer);
        fill("VersionedRootSignatureDeserializer", thunks.versioned_root_signature_deserializer);
        manager->set_method_thunks(thunks);
    }

    [[nodiscard]] u32 pointer_size() const { return m_is64 ? 8u : 4u; }
    [[nodiscard]] u64 read_ptr(GuestAddr at) const {
        return m_is64 ? memory.read_u64(at).value() : memory.read_u32(at).value();
    }
    void write_ptr(GuestAddr at, u64 value) {
        EXPECT_TRUE((m_is64 ? memory.write_u64(at, value)
                            : memory.write_u32(at, static_cast<u32>(value))).is_ok());
    }
    void w32(GuestAddr at, u32 value) { EXPECT_TRUE(memory.write_u32(at, value).is_ok()); }
    void w64(GuestAddr at, u64 value) { EXPECT_TRUE(memory.write_u64(at, value).is_ok()); }
    void zero(GuestAddr at, usize bytes) {
        const std::vector<u8> z(bytes, 0);
        EXPECT_TRUE(memory.write_bytes(at, z.data(), z.size()).is_ok());
    }

    // -- calls from the host, to set a program's objects up ------------------

    u64 call(const std::string& name, const std::vector<Arg>& args, bool wide_return = false) {
        const auto found = m_by_name.find(name);
        EXPECT_NE(found, m_by_name.end()) << name;
        if (found == m_by_name.end()) return ~u64{0};
        cpu::CpuState cpu;
        if (m_is64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kHostStack);
        usize slot = 0;
        for (usize i = 0; i < args.size(); ++i) {
            if (m_is64) {
                u64* const regs[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
                if (i < 4) *regs[i] = args[i].value;
                else w64(kHostStack + 0x28 + (i - 4) * 8, args[i].value);
                continue;
            }
            w32(kHostStack + 4 + 4 * slot++, static_cast<u32>(args[i].value));
            if (args[i].wide) w32(kHostStack + 4 + 4 * slot++, static_cast<u32>(args[i].value >> 32));
        }
        Marshaler m(memory);
        m.attach_cpu(cpu);
        call_export(*found->second, m);
        if (m_is64) return cpu.gpr.rax;
        return (cpu.gpr.rax & 0xFFFFFFFFull) | (wide_return ? (cpu.gpr.rdx & 0xFFFFFFFFull) << 32 : 0u);
    }
    u64 com(GuestAddr object, usize slot, std::vector<Arg> args, bool wide_return = false) {
        const auto name = m_by_thunk.find(read_ptr(read_ptr(object) + slot * pointer_size()));
        EXPECT_NE(name, m_by_thunk.end()) << "vtable slot " << slot;
        if (name == m_by_thunk.end()) return ~u64{0};
        args.insert(args.begin(), Arg{object});
        return call(name->second, args, wide_return);
    }
    GuestAddr iid(const Guid& value) {
        EXPECT_TRUE(memory.write_bytes(kIid, reinterpret_cast<const Byte*>(&value), sizeof(value)).is_ok());
        return kIid;
    }
    GuestAddr made(u64 hr) {
        EXPECT_EQ(hr, S_OK);
        return read_ptr(kOut);
    }
    GuestAddr device() {
        return made(call("D3D12CreateDevice",
                         {{0}, {D3D_FEATURE_LEVEL_11_0}, {iid(IID_ID3D12DEVICE)}, {kOut}}));
    }
    GuestAddr allocator(GuestAddr dev) {
        return made(com(dev, DeviceSlot::CreateCommandAllocator,
                        {{D3D12_COMMAND_LIST_TYPE_DIRECT}, {iid(IID_ID3D12COMMANDALLOCATOR)}, {kOut}}));
    }
    GuestAddr list(GuestAddr dev, GuestAddr alloc) {
        return made(com(dev, DeviceSlot::CreateCommandList,
                        {{0}, {D3D12_COMMAND_LIST_TYPE_DIRECT}, {alloc}, {0},
                         {iid(IID_ID3D12GRAPHICSCOMMANDLIST)}, {kOut}}));
    }
    GuestAddr buffer(GuestAddr dev, u64 bytes) {
        const auto& hp = layout::D3D12_HEAP_PROPERTIES[m_is64];
        const auto& rd = layout::D3D12_RESOURCE_DESC[m_is64];
        zero(kDesc, hp.size);
        zero(kDesc2, rd.size);
        w32(kDesc + hp.Type, D3D12_HEAP_TYPE_DEFAULT);
        w32(kDesc2 + rd.Dimension, D3D12_RESOURCE_DIMENSION_BUFFER);
        w64(kDesc2 + rd.Width, bytes);
        w32(kDesc2 + rd.Height, 1);
        EXPECT_TRUE(memory.write_u16(kDesc2 + rd.DepthOrArraySize, 1).is_ok());
        EXPECT_TRUE(memory.write_u16(kDesc2 + rd.MipLevels, 1).is_ok());
        w32(kDesc2 + rd.SampleDesc_Count, 1);
        w32(kDesc2 + rd.Layout, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
        return made(com(dev, DeviceSlot::CreateCommittedResource,
                        {{kDesc}, {0}, {kDesc2}, {D3D12_RESOURCE_STATE_COMMON}, {0},
                         {iid(IID_ID3D12RESOURCE)}, {kOut}}));
    }
    u64 gpu_va(GuestAddr resource) {
        return com(resource, ResourceSlot::GetGPUVirtualAddress, {}, true);
    }
    GuestAddr view_heap(GuestAddr dev, u32 count, bool visible) {
        const auto& l = layout::D3D12_DESCRIPTOR_HEAP_DESC[m_is64];
        zero(kDesc, l.size);
        w32(kDesc + l.Type, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        w32(kDesc + l.NumDescriptors, count);
        w32(kDesc + l.Flags, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0u);
        return made(com(dev, DeviceSlot::CreateDescriptorHeap,
                        {{kDesc}, {iid(IID_ID3D12DESCRIPTORHEAP)}, {kOut}}));
    }
    u64 cpu_start(GuestAddr heap) {
        (void)com(heap, DescriptorHeapSlot::GetCPUDescriptorHandleForHeapStart, {{kOut2}});
        return read_ptr(kOut2);
    }
    u64 gpu_start(GuestAddr heap) {
        (void)com(heap, DescriptorHeapSlot::GetGPUDescriptorHandleForHeapStart, {{kOut2}});
        return memory.read_u64(kOut2).value();
    }

    // -- calls from guest code -----------------------------------------------

    /// do { do { body } while (--esi); tail } while (--ebx); return.
    RunResult run(const std::vector<GuestCall>& body, u32 inner, const std::vector<GuestCall>& tail = {},
                  u32 outer = 1) {
        m_code.clear();
        if (m_is64) raw({0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00});  // sub rsp, 0x88
        raw({0xBB}); u32le(outer);
        const GuestAddr outer_loop = here();
        raw({0xBE}); u32le(inner);
        const GuestAddr inner_loop = here();
        for (const GuestCall& c : body) emit(c);
        if (m_is64) raw({0xFF, 0xCE}); else raw({0x4E});  // dec esi
        raw({0x0F, 0x85}); rel32(inner_loop);
        for (const GuestCall& c : tail) emit(c);
        if (m_is64) raw({0xFF, 0xCB}); else raw({0x4B});  // dec ebx
        raw({0x0F, 0x85}); rel32(outer_loop);
        if (m_is64) raw({0x48, 0x81, 0xC4, 0x88, 0x00, 0x00, 0x00});
        raw({0xC3});
        EXPECT_LT(here(), kTeb);
        EXPECT_TRUE(memory.write_bytes(kCode, m_code.data(), m_code.size()).is_ok());

        cpu = {};
        if (m_is64) {
            cpu.init_long_mode();
            cpu.seg.gs_desc.base = kTeb;
            cpu.set_sp(kGuestStack - 8);
            w64(kGuestStack - 8, PROCESS_RETURN_SENTINEL);
        } else {
            cpu.init_protected_mode();
            cpu.seg.fs_desc.base = kTeb;
            cpu.set_sp(kGuestStack);
            w32(kGuestStack, static_cast<u32>(PROCESS_RETURN_SENTINEL));
        }
        cpu.rip = kCode;
        ProcessManager process;
        RunConfig config;
        config.max_instructions = ~u64{0};
        return run_execution_loop(cpu, memory, m_registry, process, config);
    }

    vitreo::GuestMemory memory;
    std::unique_ptr<D3D12Manager> manager;
    cpu::CpuState cpu;  ///< as the last run() left it

private:
    void map_thunks() {
        const usize bytes = 0x40000;
        EXPECT_TRUE(memory.map_region(m_registry.thunk_base(), bytes, MemoryProtection::ReadWrite).is_ok());
        std::vector<u8> slab(bytes, 0);
        for (usize at = 0; at < slab.size(); at += 16) {
            std::fill_n(slab.begin() + static_cast<std::ptrdiff_t>(at), ThunkRegistry::STUB_SIZE, u8{0x90});
        }
        EXPECT_TRUE(memory.write_bytes(m_registry.thunk_base(), slab.data(), slab.size()).is_ok());
    }
    [[nodiscard]] GuestAddr here() const { return kCode + m_code.size(); }
    void raw(std::initializer_list<u8> bytes) { m_code.insert(m_code.end(), bytes); }
    void u32le(u64 v) {
        for (int i = 0; i < 4; ++i) m_code.push_back(static_cast<u8>(v >> (8 * i)));
    }
    void u64le(u64 v) { u32le(v); u32le(v >> 32); }
    void rel32(GuestAddr target) { u32le(target - (here() + 4)); }
    void emit(const GuestCall& c) {
        if (c.guest_fp) raw({0xF2, 0x0F, 0x58, 0xC9});  // addsd xmm1, xmm1
        if (m_is64) {
            for (usize i = 3; i < c.args.size(); ++i) {
                raw({0x48, 0xB8}); u64le(c.args[i].value);                             // mov rax, imm64
                raw({0x48, 0x89, 0x44, 0x24, static_cast<u8>(0x20 + (i - 3) * 8)});    // mov [rsp+n], rax
            }
            constexpr u8 kMov[3][2] = {{0x48, 0xBA}, {0x49, 0xB8}, {0x49, 0xB9}};      // rdx r8 r9
            for (usize i = 0; i < std::min<usize>(c.args.size(), 3); ++i) {
                raw({kMov[i][0], kMov[i][1]}); u64le(c.args[i].value);
            }
            raw({0x48, 0xB9}); u64le(c.object);  // mov rcx, object
            raw({0x48, 0x8B, 0x01});             // mov rax, [rcx]
        } else {
            for (usize i = c.args.size(); i-- > 0;) {
                if (c.args[i].wide) { raw({0x68}); u32le(c.args[i].value >> 32); }
                raw({0x68}); u32le(c.args[i].value);  // push imm32
            }
            raw({0xB9}); u32le(c.object);  // mov ecx, object
            raw({0x51, 0x8B, 0x01});       // push ecx; mov eax, [ecx]
        }
        raw({0xFF, 0x90}); u32le(c.slot * pointer_size());  // call [rax + slot]
    }

    bool m_is64;
    cpu::jit::LinearReservationRegistration m_faults;
    ThunkRegistry m_registry;
    DllExports m_exports;
    std::unordered_map<std::string, const ExportEntry*> m_by_name;
    std::unordered_map<GuestAddr, std::string> m_by_thunk;
    std::vector<u8> m_code;
};

class InChainD3D12Test : public ::testing::Test {
protected:
    void SetUp() override {
        if (const char* off = in_chain_full_path_diagnostic()) {
            GTEST_SKIP() << "in-chain crossings off in this process: " << off;
        }
        JitCompiler::set_inchain_thunks_codegen_for_test(1);
        JitCompiler::set_jit_hot_threshold_for_test(1);
    }
    void TearDown() override {
        JitCompiler::set_inchain_thunks_codegen_for_test(-1);
        JitCompiler::set_jit_hot_threshold_for_test(0);
    }
};

/// The commands of @p list's recording, as text.
std::string recorded(GuestD3D12& d, GuestAddr list) {
    const CommandList* const object =
        d.manager->frontend().find<CommandList>(list, Kind::CommandList);
    if (object == nullptr || !object->recording) return "no list";
    std::string out;
    const auto put = [&out]<typename... T>(const char* name, T... values) {
        out += name;
        ((out += ' ', out += std::to_string(static_cast<u64>(values))), ...);
        out += '\n';
    };
    for (const Command& command : object->recording->commands) {
        if (const auto* c = std::get_if<cmd::SetRootTable>(&command)) {
            put("table", c->compute, c->index, c->handle);
        } else if (const auto* c = std::get_if<cmd::SetRootView>(&command)) {
            put("view", c->compute, c->index, c->type, c->va);
        } else if (const auto* c = std::get_if<cmd::SetTopology>(&command)) {
            put("topology", c->topology);
        } else if (const auto* c = std::get_if<cmd::SetIndexBuffer>(&command)) {
            put("indices", c->va, c->size, c->format);
        } else if (const auto* c = std::get_if<cmd::SetVertexBuffers>(&command)) {
            put("vertices", c->start, c->views.size());
            for (const VertexBufferView& v : c->views) put(" ", v.va, v.size, v.stride);
        } else if (const auto* c = std::get_if<cmd::SetRootConstants>(&command)) {
            put("constants", c->compute, c->index, c->offset, c->values.size());
            for (const u32 v : c->values) put(" ", v);
        } else if (const auto* c = std::get_if<cmd::DrawIndexed>(&command)) {
            put("draw", c->index_count, c->instance_count, c->start_index, c->base_vertex,
                c->start_instance);
        } else {
            put("command", command.index());
        }
    }
    return out;
}

// Every way a call can cross records the same commands and writes the same
// descriptors, and hands the guest its registers and stack back alike.
TEST_F(InChainD3D12Test, EveryCrossingRecordsTheSame) {
    for (const bool is64 : {true, false}) {
        SCOPED_TRACE(is64 ? "x64" : "x86");
        GuestD3D12 d(is64);
        const GuestAddr dev = d.device();
        const GuestAddr alloc = d.allocator(dev);
        const GuestAddr resource = d.buffer(dev, 0x40000);
        const u64 va = d.gpu_va(resource);
        const GuestAddr online = d.view_heap(dev, 64, true), offline = d.view_heap(dev, 64, false);
        const u64 to = d.cpu_start(online), from = d.cpu_start(offline), table = d.gpu_start(online);
        const u32 step = d.manager->frontend().descriptor_increment();
        const auto& srv = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[is64];
        const GuestAddr view = kArgs, starts = kArgs + 0x200, views = kArgs + 0x400, index_view = kArgs + 0x480;
        d.zero(view, srv.size);
        d.w32(view + srv.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        d.w32(view + srv.Shader4ComponentMapping, 0x1688);
        d.w32(view + srv.Buffer_NumElements, 16);
        d.w32(view + srv.Buffer_StructureByteStride, 32);
        d.write_ptr(starts, to + 8 * step);
        d.w32(starts + 0x40, 2);
        d.write_ptr(starts + 0x80, from + 4 * step);
        d.write_ptr(starts + 0x80 + d.pointer_size(), from + 3 * step);
        const auto& vbv = layout::D3D12_VERTEX_BUFFER_VIEW[is64];
        for (u32 i = 0; i < 2; ++i) {
            d.w64(views + i * vbv.size + vbv.BufferLocation, va + i * 0x1000);
            d.w32(views + i * vbv.size + vbv.SizeInBytes, 0x800);
            d.w32(views + i * vbv.size + vbv.StrideInBytes, 20 + i * 4);
        }
        const auto& ibv = layout::D3D12_INDEX_BUFFER_VIEW[is64];
        d.w64(index_view + ibv.BufferLocation, va + 0x8000);
        d.w32(index_view + ibv.SizeInBytes, 0x600);
        d.w32(index_view + ibv.Format, DXGI_FORMAT_R32_UINT);

        const auto program = [&](GuestAddr list) {
            return std::vector<GuestCall>{
                {dev, DeviceSlot::CreateShaderResourceView, {{resource}, {view}, {from + 3 * step}}},
                {dev, DeviceSlot::CreateShaderResourceView, {{0}, {view}, {from + 4 * step}}},
                {dev, DeviceSlot::CopyDescriptorsSimple, {{2}, {to + 5 * step}, {from + 3 * step}, {0}}},
                {dev, DeviceSlot::CopyDescriptors,
                 {{1}, {starts}, {starts + 0x40}, {2}, {starts + 0x80}, {0}, {0}}},
                {list, List::IASetPrimitiveTopology, {{4}}},
                {list, List::SetGraphicsRootDescriptorTable, {{1}, wide(table + 5 * step)}},
                {list, List::SetComputeRootDescriptorTable, {{3}, wide(table)}, true},
                {list, List::SetGraphicsRootConstantBufferView, {{2}, wide(va + 0x100)}},
                {list, List::SetComputeRootUnorderedAccessView, {{4}, wide(va + 0x200)}},
                {list, List::SetGraphicsRoot32BitConstant, {{5}, {0xABCD}, {7}}},
                {list, List::IASetVertexBuffers, {{1}, {2}, {views}}},
                {list, List::IASetIndexBuffer, {{index_view}}},
                {list, List::DrawIndexedInstanced, {{36}, {2}, {3}, {static_cast<u32>(-4)}, {5}}, true},
            };
        };
        struct Arm {
            const char* name;
            bool in_chain;
            u32 hot;
        };
        constexpr u32 kLoops = 40;
        std::string commands[3];
        std::vector<Descriptor> slots[3];
        cpu::CpuState cpus[3];
        const Arm arms[] = {{"in-chain", true, 1},
                            {"dispatcher", false, 1},
                            {"interpreter", false, JitCompiler::kJitHotThresholdMax}};
        for (usize a = 0; a < std::size(arms); ++a) {
            SCOPED_TRACE(arms[a].name);
            JitCompiler::set_inchain_thunks_codegen_for_test(arms[a].in_chain ? 1 : 0);
            JitCompiler::set_jit_hot_threshold_for_test(arms[a].hot);
            const GuestAddr list = d.list(dev, alloc);
            const RunResult result = d.run(program(list), kLoops);
            ASSERT_TRUE(result.success) << result.error_message;
            cpus[a] = d.cpu;
            commands[a] = recorded(d, list);
            const auto* heap = d.manager->frontend().find<DescriptorHeap>(online, Kind::DescriptorHeap);
            ASSERT_NE(heap, nullptr);
            slots[a].assign(heap->records.data(), heap->records.data() + heap->records.size());
            EXPECT_EQ(d.com(list, List::Close, {}), S_OK);
            EXPECT_EQ(d.com(alloc, CommandAllocatorSlot::Reset, {}), S_OK);
        }
        EXPECT_EQ(std::count(commands[0].begin(), commands[0].end(), '\n'),
                  static_cast<std::ptrdiff_t>(kLoops * (9 + 1 + 2)));
        for (usize a = 1; a < std::size(arms); ++a) {
            SCOPED_TRACE(arms[a].name);
            EXPECT_EQ(commands[0], commands[a]);
            for (usize slot = 0; slot < slots[0].size(); ++slot) {
                const Descriptor &x = slots[0][slot], &y = slots[a][slot];
                EXPECT_EQ(x.type, y.type) << slot;
                EXPECT_EQ(x.resource, y.resource) << slot;
                EXPECT_EQ(x.resource_serial, y.resource_serial) << slot;
                EXPECT_EQ(x.num_elements, y.num_elements) << slot;
                EXPECT_EQ(x.structure_stride, y.structure_stride) << slot;
            }
            for (u8 r = 0; r < 16; ++r) {
                if (r == 1 || r == 2 || (r >= 8 && r < 12)) continue;  // volatile
                EXPECT_EQ(cpus[0].gpr.get64(r), cpus[a].gpr.get64(r)) << "gpr " << int(r);
            }
            EXPECT_EQ(cpus[0].sse.xmm[1].u64_[0], cpus[a].sse.xmm[1].u64_[0]);
        }
        EXPECT_EQ(slots[0][5].resource, resource);
        EXPECT_EQ(slots[0][6].resource, 0u);
        EXPECT_EQ(slots[0][8].resource, 0u);
        EXPECT_EQ(slots[0][9].resource, resource);
    }
}

// The brief entries take a call only while no exclusive caller is in or
// waiting and the object is a live one; whatever they refuse is untouched.
TEST_F(InChainD3D12Test, ABriefEntryRefusesWhatItWouldHaveToWaitFor) {
    GuestD3D12 d(true);
    Frontend& frontend = d.manager->frontend();
    const GuestAddr dev = d.device();
    const GuestAddr list = d.list(dev, d.allocator(dev));
    const auto draw = [&](GuestAddr self) {
        cpu::CpuState cpu;
        cpu.init_long_mode();
        cpu.set_sp(kHostStack);
        cpu.gpr.rcx = self;
        cpu.gpr.rdx = 4;
        cpu.gpr.rax = 0x55;
        Marshaler m(d.memory);
        m.attach_cpu(cpu);
        const bool made = frontend.brief_command_list_entry(m, List::IASetPrimitiveTopology);
        EXPECT_EQ(cpu.gpr.rax, made ? 0u : 0x55u);
        return made;
    };
    const auto count = [&] {
        return frontend.find<CommandList>(list, Kind::CommandList)->recording->commands.size();
    };
    const auto elsewhere = [&](GuestAddr self) {
        return std::async(std::launch::async, [&, self] { return draw(self); }).get();
    };
    EXPECT_TRUE(draw(list));
    EXPECT_TRUE(elsewhere(list));
    EXPECT_EQ(count(), 2u);
    {
        const FrontendLock exclusive(frontend);
        EXPECT_FALSE(draw(list)) << "a nested call";
        EXPECT_FALSE(elsewhere(list)) << "an exclusive caller is in";
    }
    {
        const FrontendLock shared(frontend, FrontendRwLock::Mode::Shared);
        EXPECT_FALSE(draw(list)) << "a nested call";
        EXPECT_TRUE(elsewhere(list));
    }
    EXPECT_FALSE(draw(dev)) << "not a command list";
    EXPECT_FALSE(draw(0));
    EXPECT_EQ(count(), 3u);
    // Its own cache does not outlive the list.
    EXPECT_TRUE(draw(list));
    EXPECT_EQ(d.com(list, List::Close, {}), S_OK);
    EXPECT_EQ(d.com(list, 2, {}), 0u);
    EXPECT_FALSE(draw(list));
}

TEST_F(InChainD3D12Test, NanosecondsACall) {
    if (std::getenv("VITREO_CROSSING_BENCH") == nullptr) GTEST_SKIP() << "a measurement";
    const char* const only = std::getenv("VITREO_CROSSING_ROW");
    const char* const more = std::getenv("VITREO_CROSSING_LOOPS");
    const u32 outer = more != nullptr ? static_cast<u32>(std::strtoul(more, nullptr, 10)) : 200;
    constexpr u32 kInner = 256;
    constexpr u32 kUnroll = 8;
    for (const bool is64 : {true, false}) {
        GuestD3D12 d(is64);
        const GuestAddr dev = d.device();
        const GuestAddr alloc = d.allocator(dev);
        const GuestAddr list = d.list(dev, alloc);
        const GuestAddr resource = d.buffer(dev, 0x40000);
        const u64 va = d.gpu_va(resource);
        const GuestAddr online = d.view_heap(dev, 4096, true);
        const GuestAddr offline = d.view_heap(dev, 4096, false);
        const u64 to = d.cpu_start(online), from = d.cpu_start(offline), table = d.gpu_start(online);
        const u32 step = d.manager->frontend().descriptor_increment();

        // A structured-buffer view for every offline slot.
        const auto& srv = layout::D3D12_SHADER_RESOURCE_VIEW_DESC[is64];
        const GuestAddr view = kArgs;
        d.zero(view, srv.size);
        d.w32(view + srv.ViewDimension, D3D12_SRV_DIMENSION_BUFFER);
        d.w32(view + srv.Shader4ComponentMapping, 0x1688);
        d.w32(view + srv.Buffer_NumElements, 16);
        d.w32(view + srv.Buffer_StructureByteStride, 16);
        for (u32 i = 0; i < 64; ++i) {
            (void)d.com(dev, DeviceSlot::CreateShaderResourceView, {{resource}, {view}, {from + i * step}});
        }
        const GuestAddr starts = kArgs + 0x200;  // CopyDescriptors' arrays: 1 range to, 8 from
        d.write_ptr(starts, to);
        d.w32(starts + 0x40, 8);
        for (u32 i = 0; i < 8; ++i) d.write_ptr(starts + 0x80 + i * d.pointer_size(), from + (7 - i) * step);
        const GuestAddr index_view = kArgs + 0x400, vertex_views = kArgs + 0x440;
        const auto& ibv = layout::D3D12_INDEX_BUFFER_VIEW[is64];
        d.w64(index_view + ibv.BufferLocation, va);
        d.w32(index_view + ibv.SizeInBytes, 0x1000);
        d.w32(index_view + ibv.Format, DXGI_FORMAT_R16_UINT);
        const auto& vbv = layout::D3D12_VERTEX_BUFFER_VIEW[is64];
        for (u32 i = 0; i < 4; ++i) {
            d.w64(vertex_views + i * vbv.size + vbv.BufferLocation, va + i * 0x1000);
            d.w32(vertex_views + i * vbv.size + vbv.SizeInBytes, 0x1000);
            d.w32(vertex_views + i * vbv.size + vbv.StrideInBytes, 16);
        }
        const GuestAddr barrier = kArgs + 0x600;
        const auto& rb = layout::D3D12_RESOURCE_BARRIER[is64];
        d.zero(barrier, rb.size);
        d.w32(barrier + rb.Type, D3D12_RESOURCE_BARRIER_TYPE_TRANSITION);
        d.write_ptr(barrier + rb.Transition_pResource, resource);
        d.w32(barrier + rb.Transition_Subresource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
        d.w32(barrier + rb.Transition_StateBefore, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        d.w32(barrier + rb.Transition_StateAfter, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        const std::vector<GuestCall> again{{list, List::Close, {}}, {list, List::Reset, {{alloc}, {0}}}};
        struct Row {
            const char* name;
            GuestCall call;
        };
        const Row rows[] = {
            {"GetDescriptorHandleIncrementSize", {dev, DeviceSlot::GetDescriptorHandleIncrementSize, {{0}}}},
            {"SetGraphicsRootDescriptorTable", {list, List::SetGraphicsRootDescriptorTable, {{1}, wide(table)}}},
            {"SetGraphicsRootConstantBufferView", {list, List::SetGraphicsRootConstantBufferView, {{2}, wide(va)}}},
            {"  the same behind guest FP", {list, List::SetGraphicsRootConstantBufferView, {{2}, wide(va)}, true}},
            {"IASetPrimitiveTopology", {list, List::IASetPrimitiveTopology, {{4}}}},
            {"IASetIndexBuffer", {list, List::IASetIndexBuffer, {{index_view}}}},
            {"IASetVertexBuffers (4)", {list, List::IASetVertexBuffers, {{0}, {4}, {vertex_views}}}},
            {"DrawIndexedInstanced", {list, List::DrawIndexedInstanced, {{36}, {1}, {0}, {0}, {0}}}},
            {"ResourceBarrier (1)", {list, List::ResourceBarrier, {{1}, {barrier}}}},
            {"CreateConstantBufferView (null)", {dev, DeviceSlot::CreateConstantBufferView, {{0}, {from}}}},
            {"CreateShaderResourceView", {dev, DeviceSlot::CreateShaderResourceView, {{resource}, {view}, {from}}}},
            {"CopyDescriptorsSimple (1)", {dev, DeviceSlot::CopyDescriptorsSimple, {{1}, {to}, {from}, {0}}}},
            {"CopyDescriptors (1 x 8 from 8)",
             {dev, DeviceSlot::CopyDescriptors,
              {{1}, {starts}, {starts + 0x40}, {8}, {starts + 0x80}, {0}, {0}}}},
        };
        const auto measure = [&](const char* name, const std::vector<GuestCall>& body) {
            if (only != nullptr && std::string(name).find(only) == std::string::npos) return;
            const u32 inner = kInner * kUnroll / static_cast<u32>(body.size());
            (void)d.run(body, inner, again, 2);  // compile, and settle the process-wide gates
            double best = 1e9;
            for (int i = 0; i < 3; ++i) {
                const auto start = std::chrono::steady_clock::now();
                const RunResult result = d.run(body, inner, again, outer);
                const double ns =
                    std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
                EXPECT_TRUE(result.success) << result.error_message;
                best = std::min(best, ns / (static_cast<double>(outer) * inner * static_cast<double>(body.size())));
            }
            std::printf("[d3d12-call] %s %-36s %6.1f ns\n", is64 ? "x64" : "x86", name, best);
        };
        for (const Row& row : rows) measure(row.name, std::vector<GuestCall>(kUnroll, row.call));

        // As an app's descriptor cache copies: every source in another of
        // many heaps, the destination moving on.
        constexpr u32 kHeaps = 256, kHeapSlots = 256, kCopies = 64;
        std::vector<u64> heaps;
        for (u32 i = 0; i < kHeaps; ++i) heaps.push_back(d.cpu_start(d.view_heap(dev, kHeapSlots, false)));
        const auto source = [&](u32 n) { return heaps[n * 97u % kHeaps] + (n * 53u % kHeapSlots) * step; };
        std::vector<GuestCall> simple, eight;
        for (u32 i = 0; i < kCopies; ++i) {
            simple.push_back({dev, DeviceSlot::CopyDescriptorsSimple,
                              {{1}, {to + i * 8u * step}, {source(i)}, {0}}});
            const GuestAddr arrays = kArgs + 0x800 + i * 0x60;
            d.write_ptr(arrays, to + i * 8u * step);
            d.w32(arrays + 8, 8);
            for (u32 k = 0; k < 8; ++k) {
                d.write_ptr(arrays + 0x10 + k * d.pointer_size(), source(1000 + i * 8 + k));
            }
            eight.push_back({dev, DeviceSlot::CopyDescriptors,
                             {{1}, {arrays}, {arrays + 8}, {8}, {arrays + 0x10}, {0}, {0}}});
        }
        measure("CopyDescriptorsSimple, 256 heaps", simple);
        measure("CopyDescriptors (8), 256 heaps", eight);
    }
}

}  // namespace
