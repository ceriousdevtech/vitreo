// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file nt_uuid_allocator.hpp
/// @brief The system-wide UUID time allocator behind NtAllocateUuids, the
///        kernel half of rpcrt4!UuidCreateSequential.
///
/// Measured on Windows 11 (tests/oracle_data/rpc_uuid_sequential_probe and
/// nt_allocate_uuids_probe .expected):
///   - NtAllocateUuids(Time, Range, Sequence, Seed) returns
///     RPC_NT_UUID_LOCAL_ONLY (0x40020056) and hands out a block of
///     Range = 10000 timestamps starting at Time, which is the system time
///     (FILETIME, 1601 epoch) minus one second.
///   - Sequence is one 32-bit value per boot; rpcrt4 uses its low 14 bits as
///     the clock sequence.
///   - Seed is the 6-byte node every caller on the machine gets: random, not
///     an adapter MAC, with the multicast bit (bit 0 of byte 0) set.
///   - A NULL output pointer returns STATUS_ACCESS_VIOLATION (it does not
///     raise).
///
/// The state is system-wide on Windows (one kernel), so here it lives in one
/// shared-memory page for every guest process in the IPC scope: two
/// processes never receive overlapping blocks, and all of them see the same
/// Sequence and Seed. A scope that every process has left starts over with a
/// new Sequence and Seed, as a reboot does on Windows.

#include <vitreo/common.hpp>

#include <array>

namespace vitreo::winapi::inline ntdll {

inline constexpr u32 kRpcNtUuidLocalOnly = 0x40020056u;
inline constexpr u32 kUuidAllocationRange = 10000;
/// The block starts this far (100 ns units) before the current system time.
inline constexpr u64 kUuidAllocationLag = 10'000'000;

struct UuidAllocation {
    u64 time = 0;                 ///< first timestamp, FILETIME (1601) units
    u32 range = 0;                ///< timestamps in the block
    u32 sequence = 0;             ///< per-boot sequence (clock seq = & 0x3FFF)
    std::array<u8, 6> seed{};     ///< node
};

/// Allocate the next block of UUID timestamps. Blocks never overlap and
/// never move backwards, across every process of the scope.
[[nodiscard]] UuidAllocation allocate_uuids();

}  // namespace vitreo::winapi::ntdll
