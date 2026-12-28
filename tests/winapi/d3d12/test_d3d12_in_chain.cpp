// SPDX-License-Identifier: LGPL-2.1-only
//
// The in-chain contract class of the D3D12 COM methods
// (winapi/graphics/d3d12/d3d12_in_chain.hpp), keyed by the SDK header's
// method names (d3d12_vtables.hpp):
//   * every ID3D12GraphicsCommandList recording method is class A -- a
//     D3D12 list holds no reference on what it records, so recording never
//     destroys an object and never runs guest code;
//   * its IUnknown / ID3D12Object / ID3D12DeviceChild slots (a final
//     Release runs guest private-data Releases and destruction callbacks)
//     stay on the dispatcher crossing;
//   * the device's descriptor writes and copies and the descriptor heap's
//     queries are A; every other device / heap slot is None.

#include <gtest/gtest.h>

#include "winapi/graphics/d3d12/d3d12.hpp"
#include "winapi/graphics/d3d12/d3d12_in_chain.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/metal/metal_device.hpp"

#include <set>
#include <string>
#include <string_view>
#include <unordered_map>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::d3d12;

TEST(D3D12InChainClassTest, EveryCommandListMethodHasExactlyOneRule) {
    std::set<std::string_view> seen;
    const usize table = table_for(Kind::CommandList);
    for (usize slot = 0; slot < GRAPHICS_COMMAND_LIST_METHOD_COUNT; ++slot) {
        const std::string_view name = GRAPHICS_COMMAND_LIST_METHOD_NAMES[slot];
        const D3D12InChainRule* rule = command_list_in_chain_rule(name);
        ASSERT_NE(rule, nullptr) << "slot " << slot << " " << name;
        EXPECT_FALSE(rule->reason.empty()) << name;
        EXPECT_TRUE(seen.insert(name).second) << name << " named twice";
        EXPECT_EQ(d3d12_method_contract_class(table, slot), rule->cls) << name;
        // Recording slots are A; the IUnknown / ID3D12Object slots and
        // GetType keep the dispatcher crossing.
        EXPECT_EQ(rule->cls, slot >= GraphicsCommandListSlot::Close
                                 ? InChainClass::A : InChainClass::None)
            << name;
    }
    EXPECT_EQ(seen.size(), GRAPHICS_COMMAND_LIST_METHOD_COUNT);
    EXPECT_EQ(d3d12_method_contract_class(table, GRAPHICS_COMMAND_LIST_METHOD_COUNT),
              InChainClass::None);
    EXPECT_EQ(command_list_in_chain_rule("NotAMethod"), nullptr);
}

TEST(D3D12InChainClassTest, OnlyTheDescriptorCallsOfTheDeviceAndHeapAreInChain) {
    const std::set<std::string_view> device_a{
        "CreateConstantBufferView", "CreateShaderResourceView",
        "CreateUnorderedAccessView", "CreateRenderTargetView",
        "CreateDepthStencilView", "CreateSampler", "CreateSampler2",
        "CreateSamplerFeedbackUnorderedAccessView", "CopyDescriptors",
        "CopyDescriptorsSimple", "GetDescriptorHandleIncrementSize",
        "GetCopyableFootprints", "GetCopyableFootprints1"};
    usize found = 0;
    const usize device = table_for(Kind::Device);
    for (usize slot = 0; slot < DEVICE_METHOD_COUNT; ++slot) {
        const std::string_view name = DEVICE_METHOD_NAMES[slot];
        const bool a = device_a.count(name) != 0;
        found += a ? 1 : 0;
        EXPECT_EQ(d3d12_method_contract_class(device, slot),
                  a ? InChainClass::A : InChainClass::None) << name;
    }
    EXPECT_EQ(found, device_a.size()) << "a rule names a method the header lacks";
    const usize heap = table_for(Kind::DescriptorHeap);
    for (usize slot = 0; slot < DESCRIPTOR_HEAP_METHOD_COUNT; ++slot) {
        EXPECT_EQ(d3d12_method_contract_class(heap, slot),
                  slot >= DescriptorHeapSlot::GetDesc ? InChainClass::A
                                                      : InChainClass::None)
            << DESCRIPTOR_HEAP_METHOD_NAMES[slot];
    }
    // Every other interface stays on the dispatcher crossing.
    for (const Kind kind : {Kind::CommandQueue, Kind::CommandAllocator, Kind::Fence,
                            Kind::Resource, Kind::Heap, Kind::SwapChain}) {
        const usize table = table_for(kind);
        for (usize slot = 0; slot < INTERFACE_TABLES[table].method_count; ++slot) {
            EXPECT_EQ(d3d12_method_contract_class(table, slot), InChainClass::None)
                << INTERFACE_TABLES[table].export_name << "::"
                << INTERFACE_TABLES[table].method_names[slot];
        }
    }
}

TEST(D3D12InChainClassTest, CallsThatCanWaitOrWriteGuestMemoryAreNotBrief) {
    const std::set<std::string_view> whole{"Close", "Reset", "GetCopyableFootprints",
                                           "GetCopyableFootprints1"};
    usize brief = 0;
    for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
        const InterfaceTable& row = INTERFACE_TABLES[table];
        for (usize slot = 0; slot < row.method_count; ++slot) {
            const bool expected = in_chain_eligible(d3d12_method_contract_class(table, slot)) &&
                                  table != table_for(Kind::DescriptorHeap) &&
                                  !whole.contains(row.method_names[slot]);
            EXPECT_EQ(d3d12_method_is_brief(table, slot), expected)
                << row.export_name << "::" << row.method_names[slot];
            brief += expected ? 1 : 0;
        }
        EXPECT_FALSE(d3d12_method_is_brief(table, row.method_count));
    }
    EXPECT_EQ(brief, (GRAPHICS_COMMAND_LIST_METHOD_COUNT - GraphicsCommandListSlot::Close - 2u) + 11u);
}

TEST(D3D12InChainClassTest, ExportsCarryTheirClassAndADirectEntry) {
    GuestMemory memory;
    D3D12Manager manager(memory, true, ::vitreo::graphics::MetalDevice::instance());
    const DllExports exports = create_d3d12_thunks(manager);
    std::unordered_map<std::string, const ExportEntry*> by_name;
    for (const auto& entry : exports.entries) by_name[entry.name] = &entry;
    const bool on = ::vitreo::switches::d3d12::d3d12_in_chain.enabled();
    for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
        const InterfaceTable& row = INTERFACE_TABLES[table];
        for (usize slot = 0; slot < row.method_count; ++slot) {
            const std::string name = d3d12_method_export_name(row.export_name, slot);
            const auto it = by_name.find(name);
            ASSERT_NE(it, by_name.end()) << name;
            const ExportEntry& entry = *it->second;
            const InChainClass contract = d3d12_method_contract_class(table, slot);
            EXPECT_EQ(entry.in_chain, on ? contract : InChainClass::None) << name;
            const bool recording = table == table_for(Kind::CommandList) &&
                                   slot >= GraphicsCommandListSlot::Close;
            if (recording || (on && in_chain_eligible(contract))) {
                EXPECT_NE(entry.direct.fn, nullptr) << name;
                EXPECT_EQ(entry.direct.slot, slot) << name;
                EXPECT_EQ(entry.stdcall_bytes, row.stdcall_bytes[slot]) << name;
            }
            const bool fast = table != table_for(Kind::CommandList) ||
                              ::vitreo::switches::d3d12::d3d12_cmdlist_fast_entry.enabled();
            EXPECT_EQ(entry.direct.brief != nullptr,
                      fast && entry.direct.fn != nullptr && d3d12_method_is_brief(table, slot))
                << name;
        }
    }
}
