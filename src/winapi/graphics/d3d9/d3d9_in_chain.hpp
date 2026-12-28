// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d9_in_chain.hpp
/// @brief The in-chain contract class (winapi::InChainClass) of the D3D9 COM
/// methods translated code may serve without a dispatcher round trip.
///
/// The class is a property of the METHOD, keyed by the interface and the name
/// d3d9.h puts in its vtable slot (d3d9_interfaces.cpp), never by a slot
/// number. A method no rule names is None and keeps the dispatcher crossing:
/// everything that drives a window or a display mode (CreateDevice, Reset,
/// Present, the cursor and dialog-box methods, a device's or swap chain's
/// final Release) sends window messages to the program, and GetDC/ReleaseDC
/// belong to GDI.

#include "winapi/core/thunk_registry.hpp"
#include "winapi/graphics/d3d9/d3d9.hpp"

namespace vitreo::winapi::inline d3d9 {

/// The class of vtable slot @p slot of @p iface; None for a slot past the
/// table.
[[nodiscard]] InChainClass d3d9_method_in_chain_class(D3D9InterfaceId iface,
                                                      usize slot) noexcept;

/// Whether an in-chain call of the slot can keep to DirectThunk::brief's
/// terms while the frontend lock is free (D3D9Manager::brief_method): a method
/// that only stores device state or counts a reference. Not the methods that
/// write guest memory, which can be watched for code, nor the ones that record
/// a draw, which can wait for the command stream.
[[nodiscard]] bool d3d9_method_is_brief(D3D9InterfaceId iface,
                                        usize slot) noexcept;

/// Whether the brief form also keeps to DirectHandler::leaf's terms: it moves
/// words and counts references, and computes with no float.
[[nodiscard]] bool d3d9_method_is_leaf(D3D9InterfaceId iface,
                                       usize slot) noexcept;

}  // namespace vitreo::winapi::d3d9
