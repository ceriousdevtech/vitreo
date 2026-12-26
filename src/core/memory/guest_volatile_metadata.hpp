#pragma once

/// @file guest_volatile_metadata.hpp
/// @brief Per-module MSVC volatile metadata: which x64 instructions of a
/// loaded image may access memory without x86-TSO acquire/release ordering.
///
/// Contract (Microsoft Learn, "/volatileMetadata (Generate metadata on
/// volatile memory accesses)"): an x64 image built with /volatileMetadata
/// identifies its volatile memory accesses so an emulator running it on ARM64
/// "can improve performance by not using acquire/release semantics on those
/// accesses it knows aren't volatile"; without metadata every access is
/// treated as volatile. IMAGE_LOAD_CONFIG_DIRECTORY64::VolatileMetadataPointer
/// (Windows SDK 10.0.26100 winnt.h, offset 0x100) is the VA of the record.
/// The record is in no public header; its layout and the meaning of its two
/// tables were measured on MSVC 19.44's own output
/// (tools/oracle_probe/volatile_metadata_probe.cpp, .expected):
///
///   u32 Size (0x18), u32 Version, u32 AccessTable RVA, u32 AccessTable bytes,
///   u32 InfoRangeTable RVA, u32 InfoRangeTable bytes
///   AccessTable: u32 instruction-start RVAs of volatile accesses -- volatile
///     and std::atomic loads/stores (relaxed included), XCHG, LOCK RMW,
///     Interlocked*, and the locked op of a fence.
///   InfoRangeTable: {u32 RVA, u32 size} code ranges the metadata describes.
///
/// An instruction may be relaxed only when it lies wholly inside an info
/// range, no access-table entry falls inside it, and none of the pages it
/// occupies was written or re-protected since load (the tables describe the
/// file's bytes).
/// Everything else -- no metadata, a malformed record, an address outside
/// every range -- keeps full TSO.

#include <vitreo/types.hpp>

#include <atomic>
#include <memory>
#include <shared_mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace vitreo {

class GuestMemory;

struct VolatileMetadataModule {
    GuestAddr base{0};
    GuestAddr end{0};
    /// Info ranges as {rva, size}, sorted by rva, merged where they touch.
    std::vector<std::pair<u32, u32>> ranges;
    /// Access-table RVAs, sorted and unique.
    std::vector<u32> accesses;
};

/// Parse and validate the volatile metadata of an x64 image mapped at
/// @p base (@p image_size bytes, relocations applied) through its load
/// config directory at @p load_config_rva / @p load_config_size. Returns
/// false, with @p why set, when the image has none or any part of it is
/// malformed (out of the image, a table size that is not a whole number of
/// entries, a record smaller than 24 bytes, ...): such an image keeps full
/// TSO everywhere. Reads guest memory only.
[[nodiscard]] bool parse_volatile_metadata(const GuestMemory& memory, GuestAddr base,
                                           u32 image_size, u32 load_config_rva,
                                           u32 load_config_size,
                                           VolatileMetadataModule& out, std::string& why);

/// Parse from an in-memory copy of the mapped image (@p image[0] is the image
/// base): the same rules as above. For tests and for callers that hold the
/// mapped bytes.
[[nodiscard]] bool parse_volatile_metadata_bytes(std::span<const u8> image, GuestAddr base,
                                                 u32 load_config_rva, u32 load_config_size,
                                                 VolatileMetadataModule& out, std::string& why);

class GuestVolatileMetadata {
public:
    /// Register a module's tables. An entry overlapping [base, end) is
    /// replaced (a module reloaded at the same place).
    void register_module(VolatileMetadataModule module);

    /// Forget every module overlapping [addr, addr + size) (unmap, release).
    void unregister_overlapping(GuestAddr addr, usize size);

    /// A write to (or protection change of) [addr, addr + size): the 4 KiB
    /// pages it touches stop relaxing for good (the tables no longer describe
    /// their bytes). (0, 0) marks every page of every module.
    void note_modified(GuestAddr addr, usize size) noexcept;

    /// Whether the instruction at [insn, insn + length) may access memory
    /// without acquire/release ordering.
    [[nodiscard]] bool relaxed(GuestAddr insn, u32 length) const noexcept;

    [[nodiscard]] bool empty() const noexcept;

private:
    struct Entry {
        VolatileMetadataModule module;
        /// One bit per 4 KiB page of [base, end), set once written.
        std::unique_ptr<std::atomic<u64>[]> modified;
        usize modified_words{0};
    };
    mutable std::shared_mutex m_mutex;
    /// Sorted by module base, non-overlapping.
    std::vector<std::shared_ptr<Entry>> m_modules;
    /// Names the current set of modules (process-unique), so a thread that
    /// has marked a page need not take the lock to mark it again.
    std::atomic<u64> m_layout{0};
};

}  // namespace vitreo
