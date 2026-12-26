// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ws2_net_record.hpp
/// @brief Winsock's side of the network call recorder
///        (winapi/networking/net_recorder.hpp).

#include "winapi/core/thunk_registry.hpp"
#include "winapi/networking/net_recorder.hpp"

#include <sys/socket.h>

namespace vitreo::winapi::inline ws2_32 {

class Ws2Manager;

/// Wrap the socket, transfer, readiness and name-resolution exports of
/// @p exports so that each call is recorded with its arguments' numbers.
void record_socket_calls(DllExports& exports, Ws2Manager& mgr, networking::NetRecorder& recorder);

/// The peer of a datagram an overlapped receive just took, for the completion
/// that the same thread reports next.
void note_recorded_peer(const sockaddr_storage& from);

/// An overlapped socket request finished after its call had returned.
void record_socket_completion(networking::NetRecorder& recorder, const Ws2Manager& mgr, u32 guest_socket,
                              GuestAddr overlapped, u32 bytes, u32 error, bool completed_synchronously);

}  // namespace vitreo::winapi::inline ws2_32
