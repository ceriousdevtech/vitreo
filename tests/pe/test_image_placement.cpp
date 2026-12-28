// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_image_placement.cpp
/// @brief Choosing an image base against host-owned address space.
///
/// Under identity mapping (the Intel native backend) the guest shares its
/// address space with the host process, so a PE's preferred ImageBase can be
/// structurally unavailable -- the main thread stack at 0x800000-0x1000000 is
/// the measured example, and no linker flag moves it. Windows already lets a
/// relocatable image load elsewhere, so the loader rebases; an image with no
/// .reloc table must fail instead.
///
/// The decision is pure address arithmetic, so it runs on both backends.

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

#include "core/memory/guest_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/mapper/image_placement.hpp"

using namespace vitreo;

namespace {
// The measured low-memory layout on the Intel target.
constexpr GuestAddr kStackHoleLo = 0x00800000;
constexpr GuestAddr kStackHoleHi = 0x01000000;
constexpr GuestAddr kDyldHoleLo  = 0x00001000;
constexpr GuestAddr kDyldHoleHi  = 0x00061000;
} // namespace

namespace {

/// Minimal ParsedPe for placement decisions -- only ImageBase, SizeOfImage,
/// bitness and the presence of a .reloc directory are consulted.
pe::ParsedPe make_pe(GuestAddr base, u32 size_of_image, bool relocatable,
                     bool is_64bit = false) {
    pe::ParsedPe pe{};
    pe.is_64bit = is_64bit;
    pe.image_base = base;
    pe.size_of_image = size_of_image;
    pe.num_data_directories = pe::DIR_COUNT;
    if (relocatable) {
        pe.data_directories[pe::DIR_BASERELOC].VirtualAddress = 0x1000;
        pe.data_directories[pe::DIR_BASERELOC].Size = 0x100;
    }
    return pe;
}

/// The measured low-memory map of the Intel target (§5.1). Reproduced exactly
/// so the placement tests answer the question the real machine asks.
void apply_measured_intel_holes(GuestMemory& mem) {
    mem.add_reserved_hole(kDyldHoleLo, kDyldHoleHi);   // dyld
    mem.add_reserved_hole(0x100000, 0x200000);
    mem.add_reserved_hole(kStackHoleLo, kStackHoleHi); // main thread stack
}

} // namespace

TEST(ImagePlacementTest, NoHolesLeavesThePreferredBaseAlone) {
    // The translated path: no holes are ever recorded, so placement must be
    // byte-for-byte the old behavior.
    GuestMemory mem;
    const auto pe = make_pe(0x400000, 0x900000, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe);
    ASSERT_TRUE(p.ok());
    EXPECT_EQ(p.base, GuestAddr{0x400000});
    EXPECT_FALSE(p.relocated);
}

TEST(ImagePlacementTest, ExplicitPreferredBaseOverridesImageBase) {
    GuestMemory mem;
    const auto pe = make_pe(0x400000, 0x10000, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe, 0x10000000);
    ASSERT_TRUE(p.ok());
    EXPECT_EQ(p.base, GuestAddr{0x10000000});
    EXPECT_FALSE(p.relocated);
}

TEST(ImagePlacementTest, ClassicWin32ImageKeepsItsPreferredBase) {
    GuestMemory mem;
    apply_measured_intel_holes(mem);
    // 3 MiB at 0x400000 fits the measured 6 MiB gap. This is the case that
    // makes the immovable main thread stack acceptable at all.
    const auto pe = make_pe(0x400000, 0x300000, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe);
    ASSERT_TRUE(p.ok());
    EXPECT_EQ(p.base, GuestAddr{0x400000});
    EXPECT_FALSE(p.relocated);
}

TEST(ImagePlacementTest, ImageTooBigForTheGapIsRebasedAboveTheStack) {
    GuestMemory mem;
    apply_measured_intel_holes(mem);
    // 9 MiB at 0x400000 runs into the stack, so it must move above it rather
    // than fail -- Windows already allows a relocatable image to load elsewhere.
    const auto pe = make_pe(0x400000, 0x900000, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe);
    ASSERT_TRUE(p.ok());
    EXPECT_TRUE(p.relocated);
    EXPECT_EQ(p.base, kStackHoleHi);
    EXPECT_FALSE(mem.overlaps_reserved_hole(p.base, 0x900000));
}

TEST(ImagePlacementTest, NonRelocatableImageFailsHonestly) {
    GuestMemory mem;
    apply_measured_intel_holes(mem);
    // No .reloc table means the absolute addresses are baked in. Placing it
    // anywhere else would be silent corruption, so this must be a hard error.
    const auto pe = make_pe(0x400000, 0x900000, /*relocatable=*/false);
    const auto p = pe::select_image_base(mem, pe);
    EXPECT_FALSE(p.ok());
    EXPECT_EQ(p.base, GuestAddr{0});
    ASSERT_NE(p.failure, nullptr);
}

TEST(ImagePlacementTest, NonRelocatableImageOutsideTheHolesStillLoads) {
    GuestMemory mem;
    apply_measured_intel_holes(mem);
    const auto pe = make_pe(0x400000, 0x300000, /*relocatable=*/false);
    const auto p = pe::select_image_base(mem, pe);
    ASSERT_TRUE(p.ok());
    EXPECT_EQ(p.base, GuestAddr{0x400000});
}

TEST(ImagePlacementTest, RebasedImageStaysAllocationGranular) {
    GuestMemory mem;
    // A hole ending mid-granule: next_address_clear_of_holes answers at page
    // granularity, but every Windows image base is a 64 KiB multiple, so the
    // result must be rounded up AND re-checked against the next hole.
    mem.add_reserved_hole(0x400000, 0x401000);
    const auto pe = make_pe(0x400000, 0x10000, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe);
    ASSERT_TRUE(p.ok());
    EXPECT_EQ(p.base % 0x10000, GuestAddr{0});
    EXPECT_EQ(p.base, GuestAddr{0x410000});
    EXPECT_FALSE(mem.overlaps_reserved_hole(p.base, 0x10000));
}

TEST(ImagePlacementTest, AlignmentPushBackIntoAHoleIsResolved) {
    GuestMemory mem;
    // Rounding 0x401000 up to 0x410000 lands inside the second hole. A single
    // align-then-query pass would return an occupied base.
    mem.add_reserved_hole(0x400000, 0x401000);
    mem.add_reserved_hole(0x405000, 0x420000);
    const auto pe = make_pe(0x400000, 0x10000, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe);
    ASSERT_TRUE(p.ok());
    EXPECT_EQ(p.base, GuestAddr{0x420000});
    EXPECT_FALSE(mem.overlaps_reserved_hole(p.base, 0x10000));
}

TEST(ImagePlacementTest, NoRoomAnywhereFailsInsteadOfWrapping) {
    GuestMemory mem;
    // The entire 32-bit user space is host-owned. There is no correct answer.
    mem.add_reserved_hole(0x1000, 0x80000000);
    const auto pe = make_pe(0x400000, 0x100000, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe);
    EXPECT_FALSE(p.ok());
    EXPECT_EQ(p.base, GuestAddr{0});
}

TEST(ImagePlacementTest, Win32ImageIsNeverPlacedAboveTheUserSpaceLimit) {
    GuestMemory mem;
    // A 32-bit process's user space ends at 2 GiB; a base above it is a
    // pointer the guest cannot form. Failing beats handing one out.
    mem.add_reserved_hole(0x1000, 0x7FF00000);
    const auto pe = make_pe(0x400000, 0x200000, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe);
    EXPECT_FALSE(p.ok());
}

TEST(ImagePlacementTest, Win64ImageIsUnaffectedByLowHoles) {
    GuestMemory mem;
    apply_measured_intel_holes(mem);
    // Win64 image bases are far above the captured range, so the whole
    // mechanism must be inert for them.
    const auto pe = make_pe(0x140000000, 0x200000, /*relocatable=*/true,
                            /*is_64bit=*/true);
    const auto p = pe::select_image_base(mem, pe);
    ASSERT_TRUE(p.ok());
    EXPECT_EQ(p.base, GuestAddr{0x140000000});
    EXPECT_FALSE(p.relocated);
}

TEST(ImagePlacementTest, ZeroSizeOfImageFailsRatherThanPlacingNothing) {
    GuestMemory mem;
    const auto pe = make_pe(0x400000, 0, /*relocatable=*/true);
    const auto p = pe::select_image_base(mem, pe);
    EXPECT_FALSE(p.ok());
}


// Windows always moves a relocatable DYNAMICBASE 64-bit executable
// (tests/oracle_data/process_startup_state_probe64.expected
// "loaded_at_file_base=0", BitField 0x04); Vitreo uses the range mirrored
// into its direct-access window. This one keeps the ordinary window: without
// HIGH_ENTROPY_VA there is no JIT view (the next test has it).
TEST(ImagePlacementTest, RelocatableDynamicBaseExecutableGetsAnAslrBase) {
    auto pe = make_pe(0x140000000ull, 0x7397600, /*relocatable=*/true, /*is_64bit=*/true);
    pe.dll_characteristics = 0x0140;  // DYNAMIC_BASE | NX_COMPAT
    pe.entry_point_rva = 0x1234;
    const GuestAddr base = pe::aslr_main_image_base(pe);
    EXPECT_GE(base, 0x00003FF600000000ull);
    EXPECT_LT(base + pe.size_of_image, 0x00003FF800000000ull);
    EXPECT_EQ(base & 0xFFFFu, 0u);
    // The same build gets the same base on every run.
    EXPECT_EQ(pe::aslr_main_image_base(pe), base);
    // A different build is placed independently.
    auto other = pe;
    other.entry_point_rva = 0x9999;
    EXPECT_NE(pe::aslr_main_image_base(other), base);

    GuestMemory mem;
    const auto placed = pe::select_image_base(mem, pe, base);
    ASSERT_TRUE(placed.ok());
    EXPECT_EQ(placed.base, base);
}

TEST(ImagePlacementTest, TheJitViewMovesTheAslrRangeIntoItsWindow) {
    auto pe = make_pe(0x140000000ull, 0x7397600, true, true);
    pe.dll_characteristics = 0x0160;
    const char* const before = std::getenv("VITREO_JIT_VIEW");
    const std::string saved = before != nullptr ? before : "";
    setenv("VITREO_JIT_VIEW", "1", 1);
    const GuestAddr base = pe::aslr_main_image_base(pe);
    if (before != nullptr) setenv("VITREO_JIT_VIEW", saved.c_str(), 1);
    else unsetenv("VITREO_JIT_VIEW");
    EXPECT_GE(base, 0x00001FF600000000ull);
    EXPECT_LE(base + pe.size_of_image, 0x00001FF800000000ull);
    EXPECT_EQ(base & 0xFFFFu, 0u);
}

TEST(ImagePlacementTest, OnlyHighEntropyExecutablesGetTheJitView) {
    // Everything of a process with the view lies at 1 TiB or above, as Windows
    // places it for exactly these executables.
    const char* const before = std::getenv("VITREO_JIT_VIEW");
    const std::string saved = before != nullptr ? before : "";
    setenv("VITREO_JIT_VIEW", "1", 1);
    auto pe = make_pe(0x140000000ull, 0x100000, true, true);
    pe.dll_characteristics = 0x0160;
    const bool high = pe::wants_linear_jit_view(pe);
    const GuestAddr high_teb = pe::primary_teb_address(pe);
    pe.dll_characteristics = 0x0140;  // may keep pointers in 32 bits
    const bool low = pe::wants_linear_jit_view(pe);
    const GuestAddr low_teb = pe::primary_teb_address(pe);
    const GuestAddr low_base = pe::aslr_main_image_base(pe);
    auto fixed = make_pe(0x140000000ull, 0x100000, false, true);
    fixed.dll_characteristics = 0x0160;  // no relocations: stays at its base
    const bool unmovable = pe::wants_linear_jit_view(fixed);
    const pe::UnmovableImageRange at = pe::unmovable_image_range(fixed);
    fixed.dll_characteristics = 0x0120;  // not DYNAMIC_BASE either, as linkers write it
    const bool unmovable_too = pe::wants_linear_jit_view(fixed);
    fixed.dll_characteristics = 0x0100;
    const bool unmovable_low = pe::wants_linear_jit_view(fixed);
    fixed.dll_characteristics = 0x0160;
    fixed.size_of_image = 0x40000000;  // reaches into the host's memory
    const bool too_large = pe::wants_linear_jit_view(fixed);
    auto elsewhere = make_pe(0x180000000ull, 0x100000, false, true);
    elsewhere.dll_characteristics = 0x0160;
    const bool too_high = pe::wants_linear_jit_view(elsewhere);
    auto narrow = make_pe(0x400000, 0x100000, true, false);
    narrow.dll_characteristics = 0x0160;
    const bool x86 = pe::wants_linear_jit_view(narrow);
    setenv("VITREO_JIT_VIEW", "0", 1);
    pe.dll_characteristics = 0x0160;
    const bool off = pe::wants_linear_jit_view(pe);
    if (before != nullptr) setenv("VITREO_JIT_VIEW", saved.c_str(), 1);
    else unsetenv("VITREO_JIT_VIEW");

    EXPECT_TRUE(high);
    EXPECT_EQ(high_teb, kLinearJitViewLow + pe::PRIMARY_TEB_ADDRESS);
    EXPECT_FALSE(low);
    EXPECT_EQ(low_teb, pe::PRIMARY_TEB_ADDRESS);
    EXPECT_GE(low_base, 0x00003FF600000000ull) << "the ordinary window's range";
    EXPECT_TRUE(unmovable);
    EXPECT_EQ(at.low, 0x140000000ull);
    EXPECT_EQ(at.high, 0x140100000ull);
    EXPECT_TRUE(unmovable_too);
    EXPECT_FALSE(unmovable_low);
    EXPECT_FALSE(too_large);
    EXPECT_FALSE(too_high);
    EXPECT_FALSE(x86);
    EXPECT_FALSE(off);
}

TEST(ImagePlacementTest, ImagesWindowsDoesNotMoveKeepTheirBase) {
    // No DYNAMIC_BASE ("fixed" probe: loaded_at_file_base=1, BitField 0).
    auto fixed = make_pe(0x140000000ull, 0x100000, true, true);
    fixed.dll_characteristics = 0x0100;
    EXPECT_EQ(pe::aslr_main_image_base(fixed), 0u);
    // No relocation table.
    auto stripped = make_pe(0x140000000ull, 0x100000, false, true);
    stripped.dll_characteristics = 0x0160;
    EXPECT_EQ(pe::aslr_main_image_base(stripped), 0u);
    // 32-bit images are not moved here.
    auto narrow = make_pe(0x400000, 0x100000, true, false);
    narrow.dll_characteristics = 0x0140;
    EXPECT_EQ(pe::aslr_main_image_base(narrow), 0u);
}
