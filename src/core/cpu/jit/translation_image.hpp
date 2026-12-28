// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_image.hpp
/// @brief Translation image container: an immutable file of translated ARM
///        code that every guest process maps executable and shares
///        physically.
///
/// macOS maps a file R|X only when its pages are covered by a code signature.
/// The writer signs the code section itself: an ad-hoc SuperBlob holding one
/// CodeDirectory (version 0x20400, CS_ADHOC, SHA-256 per 16 KiB page; layout
/// of xnu osfmk/kern/cs_blobs.h CS_CodeDirectory), stored in the file. A
/// reader re-registers that blob with fcntl(F_ADDSIGS) at the code section's
/// offset and maps the section PROT_READ|PROT_EXEC, MAP_SHARED: the kernel
/// then checks every page-in against the page hashes, so no process can alter
/// code another runs, and the pages come from the unified buffer cache, one
/// physical copy for all processes. Measured on macOS 26 (Darwin 25.6): an
/// unsigned file cannot be mapped R|X at all.
///
/// File layout (all offsets 16 KiB aligned except the trailer fields):
///   [Header, padded to 16 KiB][code][tables][signature SuperBlob]
/// The header and the tables carry a SipHash-2-4 MAC under the caller's key
/// (the store's per-capsule secret), so a reader refuses a file it did not
/// write; the code section's integrity is the kernel's page hashes.
///
/// The file is written to a temporary name, fsynced and renamed into place;
/// it is never modified afterwards (a signed page can never change).

#pragma once

#include <vitreo/types.hpp>

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace vitreo { class GuestImageRegistry; }

namespace vitreo::cpu::jit::timage {

inline constexpr usize kPageSize = 16384;

/// Write an image of @p code (padded to whole pages) and @p tables to
/// @p path, atomically. False with @p error set on any failure.
[[nodiscard]] bool write_image(const std::string& path, std::span<const u8> code,
                               std::span<const u8> tables, const u8 mac_key[16],
                               std::string& error);

/// A mapped image: code executable and shared, tables read-only.
class MappedImage {
public:
    ~MappedImage();
    MappedImage(const MappedImage&) = delete;
    MappedImage& operator=(const MappedImage&) = delete;

    [[nodiscard]] const u8* code() const noexcept { return m_code; }
    [[nodiscard]] usize code_size() const noexcept { return m_code_size; }
    [[nodiscard]] std::span<const u8> tables() const noexcept {
        return {m_tables, m_tables_size};
    }

private:
    friend std::unique_ptr<MappedImage> map_image(const std::string&, const u8[16],
                                                  std::string&);
    MappedImage() = default;
    int m_fd{-1};
    u8* m_code{nullptr};
    usize m_code_size{0};
    u8* m_tables_map{nullptr};
    usize m_tables_map_size{0};
    const u8* m_tables{nullptr};
    usize m_tables_size{0};
};

/// Map the image at @p path: verify its header and table MACs under
/// @p mac_key, register its signature and map the code R|X MAP_SHARED.
/// nullptr with @p error set when any check or mapping fails.
[[nodiscard]] std::unique_ptr<MappedImage> map_image(const std::string& path,
                                                     const u8 mac_key[16],
                                                     std::string& error);

/// Blocks in the image at @p path (0 when it is missing or not authentic
/// under @p mac_key). Reads only the headers; maps nothing.
[[nodiscard]] usize image_block_count(const std::string& path, const u8 mac_key[16]);

/// The ad-hoc SuperBlob signing @p code (whole pages), as write_image stores
/// it. Exposed for tests.
[[nodiscard]] std::vector<u8> adhoc_signature(std::span<const u8> code,
                                              const char* identifier);

// ---------------------------------------------------------------------------
// Image tables: which guest blocks an image holds and what adoption needs.
// ---------------------------------------------------------------------------

inline constexpr u32 kTableMagic = 0x54495456u;  // "VTIT"
/// 2: each block's process_stubs / mem_helpers cover every block its
/// intra-image links reach (version-1 images left them per block).
/// 3: BlockEntry carries a split block's cold range; images of this version
/// live under their own file name (image_path), so a binary that reads
/// version 2 never sees, rejects or rebuilds one.
/// 4: TableHeader carries host_helper_list_hash(): image code calls host
/// helpers by stable ID through JitContext::host_helpers
/// (emit_host_addr_imm64), valid while the ID list and its ABI are unchanged.
/// 5: each block's precise-RIP map is in the tables (BlockEntry::
/// rip_map_offset), ready for a fault handler, and code_ranges finds the block
/// of a PC. The emission kept for adoption no longer carries what the map was
/// made from.
inline constexpr u32 kTableVersion = 5;
// TableHeader::flags otherwise carries StoredKey's emitter flags.
inline constexpr u32 kInlineTsoCrossings = 1u << 31;

/// Identity of the guest image and the compile configuration an image's code
/// was emitted for. A process adopts from it only when all of it matches.
struct TableHeader {
    u32 magic{kTableMagic};
    u32 version{kTableVersion};
    u32 count{0};       ///< BlockEntry records that follow
    u32 is_64bit{0};
    u64 image_base{0};  ///< guest base the image was loaded at
    u64 image_id{0};    ///< GuestImageRegistry identity of the PE file
    u64 image_size{0};  ///< guest bytes [image_base, image_base + image_size)
    u64 cfg_hash{0};    ///< TranslationStore::config_hash of the JitConfig
    u64 pin_layout{0};  ///< select_pin_layout id every block was emitted with
    u32 ir_policy{0};   ///< ir_policy() of the emitting compiler
    u32 flags{0};       ///< StoredKey flag bits that select the emitter
    u64 thunk_lo{0};    ///< API thunk region the code was emitted against
    u64 thunk_hi{0};
    /// host_helper_list_hash() the code's helper IDs were emitted against.
    u32 helper_list_hash{0};
    u32 code_range_count{0};   ///< CodeRange records, by begin
    u32 code_ranges_offset{0};
    u32 reserved{0};
};
static_assert(sizeof(TableHeader) == 96);

/// One stretch of code (a whole block, or the hot or cold part of a split one)
/// and the BlockEntry it belongs to. Its end is that entry's.
struct CodeRange {
    u32 begin{0};  ///< from the start of the code section
    u32 block{0};
};

/// One block, sorted by guest_addr. Offsets into the tables are from the
/// start of the tables; code_offset is from the start of the code section.
struct BlockEntry {
    u64 guest_addr{0};
    u32 guest_size{0};
    u32 code_offset{0};
    u32 code_size{0};        ///< bytes; the hot part of a split block
    u32 guest_bytes_offset{0};
    u32 meta_offset{0};      ///< format-10 StoredEmission without its words and sites
    u32 meta_len{0};
    /// Split placement (jit_split_layout.hpp), as in the arena: the cold part
    /// sits at code_offset + cold_offset, inside the same 32 KiB window, so
    /// both fit 16 bits. cold_size 0: the block is one range.
    u16 cold_offset{0};
    u16 cold_size{0};
    /// Its precise-RIP map (pack_jit_rip_map), 8-byte aligned; 0: nothing in
    /// the block can fault at a guest instruction.
    u32 rip_map_offset{0};
};
static_assert(sizeof(BlockEntry) == 40);

/// The value an intra-image link's guard expects in
/// JitContext::image_link_token (a MOVZ immediate).
inline constexpr u32 kImageLinkTokenValid = 0x1ACE;

/// What this process's threads publish into image_link_token: valid until
/// any image is withdrawn, then never valid again.
[[nodiscard]] u32 current_link_token() noexcept;

/// A mapped image registered with this process.
struct LoadedImage {
    std::unique_ptr<MappedImage> map;
    TableHeader header{};
    const BlockEntry* entries{nullptr};
    std::span<const u8> tables;
    std::span<const CodeRange> code_ranges;
    /// The entry for the block starting at @p addr, or nullptr.
    [[nodiscard]] const BlockEntry* find(u64 addr) const noexcept;
};

struct LoadTarget {
    const GuestImageRegistry& registry;
    GuestAddr base;
    GuestAddr end;
    u64 id;
    bool is_64bit;
};

/// Map and register the image at @p path for this process. With a target,
/// publish only while the translated guest pages remain clean.
const LoadedImage* load_image(const std::string& path, const u8 mac_key[16],
                              std::string& error, const LoadTarget* target = nullptr);

/// The registered image whose guest range holds @p addr for this mode, or
/// nullptr. Lock-free. When several images cover the same range (a rebuild
/// mapped beside an older mapping), the newest registration wins.
[[nodiscard]] const LoadedImage* image_for(u64 addr, bool is_64bit) noexcept;

/// The registered image with this PE identity and base, or nullptr. Newest
/// registration wins when more than one matches (rebuild).
[[nodiscard]] const LoadedImage* image_for_identity(u64 image_id, u64 image_base,
                                                    bool is_64bit) noexcept;

/// True when this process has at least one mapped translation image.
[[nodiscard]] bool any_images_mapped() noexcept;

/// Monotonic count of successful load_image registrations in this process.
/// Threads compare against a thread-local to know when to drop private
/// arena translations that a newly mapped image can now serve.
[[nodiscard]] u64 image_map_epoch() noexcept;

/// Guest range of one registered image (for cache invalidation after map).
struct MappedImageRange {
    u64 base{0};
    u64 size{0};
    bool is_64bit{false};
};

/// Snapshot of every currently registered image's guest range.
[[nodiscard]] std::vector<MappedImageRange> mapped_image_ranges();

/// Stop adopting from every image in this process and fail every image edge
/// closed (the code stays mapped: a thread may still be running in it).
void withdraw_all_images() noexcept;

/// Withdraw when a guest range overlapping any registered image stops being
/// clean in this process (protection made writable, unmapped, rewritten).
void note_guest_range_unclean(u64 lo, u64 hi) noexcept;

/// TEST-ONLY: forget every registered image (their mappings are kept, as a
/// thread could still hold one) and clear the withdrawal.
void reset_for_test() noexcept;

/// Internals of image_code_live (jit_code_arena.hpp), signal safe.
[[nodiscard]] bool g_withdrawn_for_liveness() noexcept;
[[nodiscard]] bool code_in_any_image(const void* code) noexcept;
/// The packed precise-RIP map of the image block whose code holds @p pc, with
/// @p offset the PC's distance from the block's start; nullptr outside the
/// blocks of every image. A block is entered through the links of others as
/// well as by the dispatcher, so this needs no adoption. Signal safe.
[[nodiscard]] const void* rip_map_for(uintptr_t pc, u32& offset) noexcept;

}  // namespace vitreo::cpu::jit::timage
