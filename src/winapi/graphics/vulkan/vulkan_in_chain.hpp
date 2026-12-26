// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file vulkan_in_chain.hpp
/// @brief The in-chain contract class (winapi::InChainClass) of vulkan-1.dll's
/// commands (winapi/core/host_in_chain.hpp).
///
/// A game records thousands of commands per frame, each a short call. The
/// class lets translated code make that call without leaving its chain; it
/// rests on the specification of the command, keyed by its name, never on what
/// a run did.
///
/// Class A here: the command takes no VkAllocationCallbacks, so it has no guest
/// function to run (the other callbacks, a debug messenger's, belong to
/// extensions Vitreo does not have), and it returns to its caller. A command
/// that is not on the hot path of a frame is left out, whatever its contract.
///
/// With a layer enabled, an export is only a trampoline: it jumps to the first
/// layer. The in-chain crossing hands such a control transfer to the outer
/// dispatcher, as the full path does. The command the layer calls in the end,
/// an internal entry, has the class of its export.

#include "winapi/core/thunk_registry.hpp"

#include <string_view>

namespace vitreo::winapi::inline vulkan {

/// The class of @p command, named as in the specification.
[[nodiscard]] InChainClass command_in_chain_class(std::string_view command) noexcept;

/// Whether @p command is brief (ExportEntry::brief): it records into a command
/// buffer, or allocates, writes or resets descriptor sets. The specification
/// ("Command Buffers", "Descriptor Sets") has these neither wait for the device
/// nor call back, and Win32's last error is no part of it.
[[nodiscard]] bool command_is_brief(std::string_view command) noexcept;

/// Sets the class, and the briefness, of every command in @p exports, the internal entries whose
/// name is @p internal_prefix and a command's included.
void apply_in_chain_classes(DllExports& exports, std::string_view internal_prefix) noexcept;

}  // namespace vitreo::winapi::vulkan
