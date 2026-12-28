// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_in_chain.cpp
/// @brief D3D12 COM method in-chain classes (see d3d12_in_chain.hpp).
///
/// Sources: Microsoft Learn, the ID3D12GraphicsCommandList..10, ID3D12Device
/// and ID3D12DescriptorHeap reference pages, and the COM IUnknown contract.
/// The method names are the SDK header's (d3d12_vtables.hpp).
///
/// The invariant a class rests on (winapi::InChainClass): A returns to its
/// caller and runs no guest code. It may block -- the frontend lock, a
/// synchronous pipeline compile at Close -- exactly as on the dispatcher
/// path, and it may allocate.
///
/// Why recording is A on D3D12 where most D3D11 binding methods are
/// AGuestComRef: a D3D12 command list holds no reference on what it records
/// (Learn, "Managing resource lifetime": the application keeps every object
/// a list references alive until the GPU is done with it), so no recording
/// call can drop the last reference to an object, and only the final
/// Release of an object (exclusive, never a recording slot) releases its
/// private-data interfaces or runs its ID3DDestructionNotifier callbacks --
/// the frontend's only guest calls (Frontend::call_guest_unlocked). Errors
/// are deferred to Close (Learn, Close: E_FAIL / E_INVALIDARG for an invalid
/// call while recording); nothing raises.

#include "winapi/graphics/d3d12/d3d12_in_chain.hpp"

#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "winapi/graphics/d3d12/d3d12_vtables.hpp"

#include <array>

namespace vitreo::winapi::inline d3d12 {

namespace {

constexpr InChainClass A = InChainClass::A;
constexpr InChainClass N = InChainClass::None;

constexpr std::string_view kUnknownSlot =
    "IUnknown / ID3D12Object / ID3D12DeviceChild: reference counts and "
    "private data; a final Release destroys the object, releasing its "
    "private-data interfaces (SetPrivateDataInterface) and calling its "
    "destruction callbacks -- guest code. Kept on the dispatcher crossing";
constexpr std::string_view kGetType =
    "ID3D12CommandList::GetType: a value fixed at creation; kept on the "
    "dispatcher crossing with the other ID3D12Object slots (not a recording "
    "call, not worth a review)";
constexpr std::string_view kClose =
    "Close: ends recording and returns S_OK or the deferred recording error; "
    "may block (a pending pipeline, Close-time translation) and runs no "
    "guest code";
constexpr std::string_view kReset =
    "Reset: restarts recording on an allocator; returns an HRESULT. The list "
    "takes no reference on the allocator or the initial pipeline state "
    "(Learn); runs no guest code";
constexpr std::string_view kRecord =
    "records GPU work, state or a binding into the list and returns; the "
    "list holds no reference on any object it names (Learn, Managing "
    "resource lifetime), errors are deferred to Close, and it runs no guest "
    "code; it may allocate or wait for the frontend lock";
constexpr std::string_view kUnsupported =
    "unsupported feature (meta commands, work graphs, programs): records the "
    "error Close reports and returns; runs no guest code";
constexpr std::string_view kDescriptor =
    "writes or copies descriptors into a descriptor heap's guest memory "
    "(Learn: descriptors hold no reference on the resource they describe) "
    "and returns; runs no guest code";
constexpr std::string_view kDeviceValue =
    "returns a value of the device's fixed layout rules; runs no guest code";
constexpr std::string_view kDeviceLayout =
    "writes a resource's layout, from the device's fixed rules, to the "
    "caller's arrays; runs no guest code";
constexpr std::string_view kHeapValue =
    "returns the heap's description or base handle, fixed at creation; runs "
    "no guest code";

constexpr std::array<D3D12InChainRule, GRAPHICS_COMMAND_LIST_METHOD_COUNT>
    kCommandListRules{{
    {"QueryInterface", N, kUnknownSlot},
    {"AddRef", N, kUnknownSlot},
    {"Release", N, kUnknownSlot},
    {"GetPrivateData", N, kUnknownSlot},
    {"SetPrivateData", N, kUnknownSlot},
    {"SetPrivateDataInterface", N, kUnknownSlot},
    {"SetName", N, kUnknownSlot},
    {"GetDevice", N, kUnknownSlot},
    {"GetType", N, kGetType},
    {"Close", A, kClose},
    {"Reset", A, kReset},
    {"ClearState", A, kRecord},
    {"DrawInstanced", A, kRecord},
    {"DrawIndexedInstanced", A, kRecord},
    {"Dispatch", A, kRecord},
    {"CopyBufferRegion", A, kRecord},
    {"CopyTextureRegion", A, kRecord},
    {"CopyResource", A, kRecord},
    {"CopyTiles", A, kRecord},
    {"ResolveSubresource", A, kRecord},
    {"IASetPrimitiveTopology", A, kRecord},
    {"RSSetViewports", A, kRecord},
    {"RSSetScissorRects", A, kRecord},
    {"OMSetBlendFactor", A, kRecord},
    {"OMSetStencilRef", A, kRecord},
    {"SetPipelineState", A, kRecord},
    {"ResourceBarrier", A, kRecord},
    {"ExecuteBundle", A, kRecord},
    {"SetDescriptorHeaps", A, kRecord},
    {"SetComputeRootSignature", A, kRecord},
    {"SetGraphicsRootSignature", A, kRecord},
    {"SetComputeRootDescriptorTable", A, kRecord},
    {"SetGraphicsRootDescriptorTable", A, kRecord},
    {"SetComputeRoot32BitConstant", A, kRecord},
    {"SetGraphicsRoot32BitConstant", A, kRecord},
    {"SetComputeRoot32BitConstants", A, kRecord},
    {"SetGraphicsRoot32BitConstants", A, kRecord},
    {"SetComputeRootConstantBufferView", A, kRecord},
    {"SetGraphicsRootConstantBufferView", A, kRecord},
    {"SetComputeRootShaderResourceView", A, kRecord},
    {"SetGraphicsRootShaderResourceView", A, kRecord},
    {"SetComputeRootUnorderedAccessView", A, kRecord},
    {"SetGraphicsRootUnorderedAccessView", A, kRecord},
    {"IASetIndexBuffer", A, kRecord},
    {"IASetVertexBuffers", A, kRecord},
    {"SOSetTargets", A, kRecord},
    {"OMSetRenderTargets", A, kRecord},
    {"ClearDepthStencilView", A, kRecord},
    {"ClearRenderTargetView", A, kRecord},
    {"ClearUnorderedAccessViewUint", A, kRecord},
    {"ClearUnorderedAccessViewFloat", A, kRecord},
    {"DiscardResource", A, kRecord},
    {"BeginQuery", A, kRecord},
    {"EndQuery", A, kRecord},
    {"ResolveQueryData", A, kRecord},
    {"SetPredication", A, kRecord},
    {"SetMarker", A, kRecord},
    {"BeginEvent", A, kRecord},
    {"EndEvent", A, kRecord},
    {"ExecuteIndirect", A, kRecord},
    {"AtomicCopyBufferUINT", A, kRecord},
    {"AtomicCopyBufferUINT64", A, kRecord},
    {"OMSetDepthBounds", A, kRecord},
    {"SetSamplePositions", A, kRecord},
    {"ResolveSubresourceRegion", A, kRecord},
    {"SetViewInstanceMask", A, kRecord},
    {"WriteBufferImmediate", A, kRecord},
    {"SetProtectedResourceSession", A, kRecord},
    {"BeginRenderPass", A, kRecord},
    {"EndRenderPass", A, kRecord},
    {"InitializeMetaCommand", A, kUnsupported},
    {"ExecuteMetaCommand", A, kUnsupported},
    {"BuildRaytracingAccelerationStructure", A, kRecord},
    {"EmitRaytracingAccelerationStructurePostbuildInfo", A, kRecord},
    {"CopyRaytracingAccelerationStructure", A, kRecord},
    {"SetPipelineState1", A, kRecord},
    {"DispatchRays", A, kRecord},
    {"RSSetShadingRate", A, kRecord},
    {"RSSetShadingRateImage", A, kRecord},
    {"DispatchMesh", A, kRecord},
    {"Barrier", A, kRecord},
    {"OMSetFrontAndBackStencilRef", A, kRecord},
    {"RSSetDepthBias", A, kRecord},
    {"IASetIndexBufferStripCutValue", A, kRecord},
    {"SetProgram", A, kUnsupported},
    {"DispatchGraph", A, kUnsupported},
}};

// Only the eligible device methods: every other ID3D12Device slot (creation,
// residency, private data, ...) is None.
constexpr std::array<D3D12InChainRule, 13> kDeviceRules{{
    {"CreateConstantBufferView", A, kDescriptor},
    {"CreateShaderResourceView", A, kDescriptor},
    {"CreateUnorderedAccessView", A, kDescriptor},
    {"CreateRenderTargetView", A, kDescriptor},
    {"CreateDepthStencilView", A, kDescriptor},
    {"CreateSampler", A, kDescriptor},
    {"CreateSampler2", A, kDescriptor},
    {"CreateSamplerFeedbackUnorderedAccessView", A, kDescriptor},
    {"CopyDescriptors", A, kDescriptor},
    {"CopyDescriptorsSimple", A, kDescriptor},
    {"GetDescriptorHandleIncrementSize", A, kDeviceValue},
    {"GetCopyableFootprints", A, kDeviceLayout},
    {"GetCopyableFootprints1", A, kDeviceLayout},
}};

constexpr std::array<D3D12InChainRule, 3> kDescriptorHeapRules{{
    {"GetDesc", A, kHeapValue},
    {"GetCPUDescriptorHandleForHeapStart", A, kHeapValue},
    {"GetGPUDescriptorHandleForHeapStart", A, kHeapValue},
}};

template <usize N>
const D3D12InChainRule* find_rule(const std::array<D3D12InChainRule, N>& rules,
                                  std::string_view method) noexcept {
    for (const D3D12InChainRule& rule : rules) {
        if (rule.method == method) return &rule;
    }
    return nullptr;
}

}  // namespace

const D3D12InChainRule* command_list_in_chain_rule(std::string_view method) noexcept {
    return find_rule(kCommandListRules, method);
}

const D3D12InChainRule* device_in_chain_rule(std::string_view method) noexcept {
    return find_rule(kDeviceRules, method);
}

const D3D12InChainRule* descriptor_heap_in_chain_rule(std::string_view method) noexcept {
    return find_rule(kDescriptorHeapRules, method);
}

namespace {

const D3D12InChainRule* rule_of(usize table, usize slot) noexcept {
    if (table >= INTERFACE_TABLE_COUNT) return nullptr;
    const InterfaceTable& row = INTERFACE_TABLES[table];
    if (slot >= row.method_count) return nullptr;
    const std::string_view interface_name = row.export_name;
    const std::string_view method = row.method_names[slot];
    if (interface_name == "GraphicsCommandList") return command_list_in_chain_rule(method);
    if (interface_name == "Device") return device_in_chain_rule(method);
    if (interface_name == "DescriptorHeap") return descriptor_heap_in_chain_rule(method);
    return nullptr;
}

}  // namespace

InChainClass d3d12_method_contract_class(usize table, usize slot) noexcept {
    const D3D12InChainRule* const rule = rule_of(table, slot);
    return rule != nullptr ? rule->cls : N;
}

bool d3d12_method_is_brief(usize table, usize slot) noexcept {
    const D3D12InChainRule* const rule = rule_of(table, slot);
    return rule != nullptr && in_chain_eligible(rule->cls) &&
           (rule->reason == kRecord || rule->reason == kUnsupported ||
            rule->reason == kDescriptor || rule->reason == kDeviceValue);
}

InChainClass d3d12_method_in_chain_class(usize table, usize slot) noexcept {
    if (!::vitreo::switches::d3d12::d3d12_in_chain.enabled()) return N;
    return d3d12_method_contract_class(table, slot);
}

}  // namespace vitreo::winapi::d3d12
