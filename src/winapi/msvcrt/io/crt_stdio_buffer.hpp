// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file crt_stdio_buffer.hpp
/// @brief Guest-visible MSVCRT FILE buffering cells.

#include <vitreo/types.hpp>

namespace vitreo::winapi::crt_stdio_buffer {

enum class Layout : u8 {
    LegacyIobuf32,  // msvcrt.dll, msvcr80-120: struct _iobuf, x86
    LegacyIobuf64,  // the same struct on x64, with pointer-wide _ptr and _base
    UcrtOpaque32,
};

struct PublicCells {
    GuestAddr ptr;
    GuestAddr count;
    GuestAddr base;
    GuestAddr flag;
    GuestAddr file;
    GuestAddr buffer_size;
};

// Legacy MSVCRT exposes struct _iobuf directly. UCRT deliberately makes FILE
// opaque, but _get_stream_buffer_pointers exposes its three buffering cells;
// Vitreo's existing UCRT data block places those at 0x00/0x08/0x10.
constexpr PublicCells cells(Layout layout) {
    switch (layout) {
    case Layout::UcrtOpaque32: return {0x00, 0x08, 0x10, 0, 0, 0};
    case Layout::LegacyIobuf64: return {0x00, 0x08, 0x10, 0x18, 0x1C, 0x24};
    case Layout::LegacyIobuf32: break;
    }
    return {0x00, 0x04, 0x08, 0x0C, 0x10, 0x18};
}

constexpr bool is_legacy(Layout layout) { return layout != Layout::UcrtOpaque32; }

// _ptr and _base are pointers: 4 bytes in the x86 struct _iobuf, 8 in the x64
// one and in the UCRT block (whose slots are 8 bytes for both).
constexpr bool wide_pointers(Layout layout) { return layout != Layout::LegacyIobuf32; }

// The layout of a DLL family's streams in a process of this bitness.
constexpr Layout layout_for(Layout family, bool is_64bit) {
    return is_legacy(family) ? (is_64bit ? Layout::LegacyIobuf64 : Layout::LegacyIobuf32) : family;
}

// Named legacy offsets remain useful for the legacy guest emitter and its
// direct-layout tests.
constexpr GuestAddr kPtr = cells(Layout::LegacyIobuf32).ptr;
constexpr GuestAddr kCount = cells(Layout::LegacyIobuf32).count;
constexpr GuestAddr kBase = cells(Layout::LegacyIobuf32).base;
constexpr GuestAddr kFlag = cells(Layout::LegacyIobuf32).flag;
constexpr GuestAddr kFile = cells(Layout::LegacyIobuf32).file;
constexpr GuestAddr kBufSize = cells(Layout::LegacyIobuf32).buffer_size;

// A legacy (msvcrt.dll, msvcr80-120) stream that fopen allocates past the
// 20-entry _iob is a VC CRT _FILEX: the public struct _iobuf immediately
// followed by its stream lock, an RTL_CRITICAL_SECTION that
// InitializeCriticalSectionAndSpinCount(lock, _CRT_SPINCOUNT = 4000) set up.
// The lock is guest-visible ABI: mingw-w64's _lock_file/_unlock_file
// (msvcrt.dll exports neither) are linked into every mingw binary and call
// EnterCriticalSection(&((_FILEX*)stream)->lock) themselves. Measured layout
// and initial contents: tools/oracle_probe/crt_filex_lock_probe.c
// (tests/oracle_data/crt_filex_lock_probe{32,64}.expected).
constexpr GuestAddr kLegacyFileBytes32 = 0x20; // sizeof(FILE), x86
constexpr GuestAddr kLegacyFileBytes64 = 0x30; // sizeof(FILE), x64
constexpr GuestAddr kFilexLockBytes32 = 0x18;  // sizeof(CRITICAL_SECTION), x86
constexpr GuestAddr kFilexLockBytes64 = 0x28;  // sizeof(CRITICAL_SECTION), x64
constexpr u32 kFilexLockSpinCount = 4000;      // _CRT_SPINCOUNT

constexpr GuestAddr filex_lock_offset(bool is_64bit) {
    return is_64bit ? kLegacyFileBytes64 : kLegacyFileBytes32;
}

// Vitreo's private sidecar follows the largest _FILEX (x64: 0x30 + 0x28), so
// it never overlaps a public _iobuf cell or the guest-visible stream lock.
// The guest accelerators address these cells with disp8, so they stay < 0x80.
constexpr GuestAddr kSidecarBase = kLegacyFileBytes64 + kFilexLockBytes64;
constexpr GuestAddr kLock     = kSidecarBase + 0x00;
constexpr GuestAddr kMagic    = kSidecarBase + 0x04;
constexpr GuestAddr kHasRead  = kSidecarBase + 0x08;
constexpr GuestAddr kPushback = kSidecarBase + 0x0C;
constexpr GuestAddr kEof      = kSidecarBase + 0x10;
constexpr GuestAddr kCapacity = kSidecarBase + 0x14;
/// Bytes of one heap-allocated stream object (public FILE, _FILEX lock, sidecar).
constexpr GuestAddr kStreamObjectBytes = kSidecarBase + 0x18;
static_assert(kCapacity + 4 <= kStreamObjectBytes && kCapacity < 0x80,
              "sidecar cells must fit the object and a disp8");
static_assert(kLegacyFileBytes32 + kFilexLockBytes32 <= kSidecarBase,
              "the x86 _FILEX lock must end before the sidecar");

constexpr u32 kMagicValue = 0x4C494656u; // "VFIL" in little endian
constexpr usize kDefaultBufferBytes = 64 * 1024;

} // namespace vitreo::winapi::crt_stdio_buffer
