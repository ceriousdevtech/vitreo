#pragma once

/// @file d3d12_in_chain.hpp
/// @brief The in-chain contract class (winapi::InChainClass) of the D3D12
/// COM methods translated code may serve without a dispatcher round trip:
/// the ID3D12GraphicsCommandList recording methods and the device and
/// descriptor-heap descriptor calls (D3D11 precedent: d3d11_in_chain.hpp).
///
/// The class is a property of the METHOD, keyed by the method's name as the
/// SDK header puts it in its vtable slot (d3d12_vtables.hpp, generated from
/// d3d12.h), never by a hand-typed slot number and never by what a run
/// observed. The command-list table names every one of the
/// ID3D12GraphicsCommandList10 methods (D3D12InChainClassTest checks that no
/// slot falls through); the device and descriptor-heap tables name only the
/// methods that are eligible, so every other slot of those interfaces is
/// None.
///
/// VITREO_D3D12_IN_CHAIN=0 registers every D3D12 export None (the
/// dispatcher crossing for every call, the old behaviour).

#include "winapi/core/thunk_registry.hpp"

#include <string_view>

namespace vitreo::winapi::inline d3d12 {

/// One method's class and the contract it rests on.
struct D3D12InChainRule {
    std::string_view method;
    InChainClass cls;
    /// The documented behaviour the class rests on, for the inventory.
    std::string_view reason;
};

/// The rule naming @p method (an ID3D12GraphicsCommandList10 method name),
/// or null when no rule does -- a method no rule names is never in-chain.
[[nodiscard]] const D3D12InChainRule* command_list_in_chain_rule(
    std::string_view method) noexcept;

/// The rule naming @p method of ID3D12Device (any version), or null.
[[nodiscard]] const D3D12InChainRule* device_in_chain_rule(
    std::string_view method) noexcept;

/// The rule naming @p method of ID3D12DescriptorHeap, or null.
[[nodiscard]] const D3D12InChainRule* descriptor_heap_in_chain_rule(
    std::string_view method) noexcept;

/// The class of export slot @p slot of D3D12 interface table @p table
/// (d3d12::INTERFACE_TABLES): its method's rule for the command-list,
/// device and descriptor-heap tables, None for anything else, for a slot
/// past the table, and for every slot when VITREO_D3D12_IN_CHAIN is 0.
[[nodiscard]] InChainClass d3d12_method_in_chain_class(usize table,
                                                       usize slot) noexcept;

/// Whether an in-chain call of the slot can keep to DirectThunk::brief's
/// terms while the frontend lock is free (DirectHandler::brief): a method
/// that only records into its list, or only writes descriptors. Not Close and
/// Reset, which can wait for builds and translations, and not the methods
/// that write guest memory, which can be watched for code.
[[nodiscard]] bool d3d12_method_is_brief(usize table, usize slot) noexcept;

/// d3d12_method_in_chain_class without the switch: the contract alone.
[[nodiscard]] InChainClass d3d12_method_contract_class(usize table,
                                                       usize slot) noexcept;

}  // namespace vitreo::winapi::d3d12
