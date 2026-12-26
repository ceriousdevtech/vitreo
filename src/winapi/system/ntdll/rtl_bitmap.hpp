// SPDX-License-Identifier: LGPL-2.1-only
/// @file rtl_bitmap.hpp
/// @brief ntdll's RTL bitmap routines (Learn, wdm.h reference pages:
///        RtlInitializeBitMap ... RtlFindMostSignificantBit), with the
///        behaviour the pages leave open measured on Windows
///        (tools/oracle_probe/rtl_bitmap/rtl_bitmap_probe{32,64}.expected,
///        replayed by tests/winapi/ntdll/test_rtl_bitmap.cpp).
///
/// RTL_BITMAP is { ULONG SizeOfBitMap; PULONG Buffer; } (measured layout:
/// the size at +0, the buffer pointer at +4 on x86 and +8 on x64);
/// RTL_BITMAP_RUN is { ULONG StartingIndex; ULONG NumberOfBits; }.
/// The exports with no Learn page or SDK prototype are provided with the
/// prototypes measured by tools/oracle_probe/rtl_bitmap/rtl_bitmap_extra_probe.c
/// and rtl_bitmap_length_probe.c (a guessed prototype is confirmed when the
/// results match the documented routine computing the same thing):
///  - RtlNumberOf{Set,Clear}BitsInRange(PRTL_BITMAP, ULONG Start, ULONG
///    Length) -> ULONG; 0xFFFFFFFF for Length 0 or a range past the end;
///  - RtlInterlocked{Set,Clear}BitRun(PRTL_BITMAP, ULONG Start, ULONG Count),
///    RtlInterlockedClearBitRunEx: Set/ClearBits, each ULONG updated atomically;
///  - RtlCopyBitMap(PRTL_BITMAP Source, PRTL_BITMAP Destination, ULONG
///    TargetBit): Source's SizeOfBitMap bits to Destination at TargetBit;
///  - RtlExtractBitMap(PRTL_BITMAP Source, PRTL_BITMAP Destination, ULONG
///    SourceBit, ULONG NumberOfBits): to Destination bit 0;
///  - the *Ex forms (x64 only): RTL_BITMAP_EX { ULONG64 SizeOfBitMap;
///    PULONG64 Buffer; }, ULONG64 indexes and results (not found:
///    0xFFFFFFFFFFFFFFFF), otherwise the same results bit for bit (whole
///    ULONGs for Clear/SetAllBitsEx, as without Ex);
///  - RtlLengthCurrentClearRunForwardEx(PRTL_BITMAP_EX, ULONG64 From, ULONG64
///    Limit): the clear run starting at From, at most Limit;
///    RtlLengthCurrentClearRunBackwardEx(same): 1 + the clear bits just below
///    From, at most Limit (From itself is not examined).
/// A bitmap of 2^32 bits or more (Ex) is refused with a one-time
/// UNIMPLEMENTED line; From past the end of the bitmap reads nothing (Windows
/// reads past the buffer there).
#pragma once

#include <vitreo/common.hpp>

#include <vector>

namespace vitreo::winapi {

struct DllExports;

namespace rtl_bitmap {

constexpr u32 kNotFound = 0xFFFFFFFFu;

/// A bitmap's words (ceil(size / 32) ULONGs) and its size in bits.
struct Bitmap {
    std::vector<u32> words;
    u32 size = 0;

    [[nodiscard]] bool test(u32 bit) const { return (words[bit >> 5] >> (bit & 31)) & 1u; }
    void put(u32 bit, bool value) {
        if (value) words[bit >> 5] |= 1u << (bit & 31);
        else words[bit >> 5] &= ~(1u << (bit & 31));
    }
};

struct Run {
    u32 start = 0;
    u32 length = 0;
};

void clear_all(Bitmap& b);
void set_all(Bitmap& b);
void clear_bits(Bitmap& b, u32 start, u32 count);
void set_bits(Bitmap& b, u32 start, u32 count);
[[nodiscard]] bool are_bits_clear(const Bitmap& b, u32 start, u32 length);
[[nodiscard]] bool are_bits_set(const Bitmap& b, u32 start, u32 length);
[[nodiscard]] u32 find_clear_bits(const Bitmap& b, u32 number, u32 hint);
[[nodiscard]] u32 find_set_bits(const Bitmap& b, u32 number, u32 hint);
u32 find_clear_bits_and_set(Bitmap& b, u32 number, u32 hint);
u32 find_set_bits_and_clear(Bitmap& b, u32 number, u32 hint);
[[nodiscard]] u32 number_of_clear_bits(const Bitmap& b);
[[nodiscard]] u32 number_of_set_bits(const Bitmap& b);
[[nodiscard]] u32 find_longest_run_clear(const Bitmap& b, u32& start);
[[nodiscard]] u32 find_next_forward_run_clear(const Bitmap& b, u32 from, u32& start);
[[nodiscard]] u32 find_last_backward_run_clear(const Bitmap& b, u32 from, u32& start);
[[nodiscard]] std::vector<Run> find_clear_runs(const Bitmap& b, u32 max_runs, bool longest);
[[nodiscard]] i8 find_least_significant_bit(u64 value);
[[nodiscard]] u32 number_of_bits_in_range(const Bitmap& b, u32 start, u32 length, bool set);
void copy_bitmap(const Bitmap& source, Bitmap& destination, u32 target_bit);
void extract_bitmap(const Bitmap& source, Bitmap& destination, u32 source_bit, u32 count);
[[nodiscard]] u64 length_current_clear_run_forward(const Bitmap& b, u64 from, u64 limit);
[[nodiscard]] u64 length_current_clear_run_backward(const Bitmap& b, u64 from, u64 limit);
[[nodiscard]] i8 find_most_significant_bit(u64 value);

/// The exports, for ntdll of the given bitness (the *Ex forms are x64-only).
[[nodiscard]] DllExports make_exports(bool is_64bit);

}  // namespace rtl_bitmap
}  // namespace vitreo::winapi
