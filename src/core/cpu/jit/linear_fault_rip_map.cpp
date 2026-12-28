// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Per-block precise-RIP and flag-recovery metadata of the
// recoverable-fault handler (linear_fault.cpp): publication by the
// compilers, the lock-free lookups the handler and the sampled
// perf-window helper make, the elided flag-record rebuild, and
// retirement on arena reclaim.
//
// Split out of linear_fault.cpp as pure code motion: every line below the
// includes is verbatim from that file.

#include <type_traits>
#include <new>
#include "linear_fault.hpp"
#include "jit_compiler.hpp"
#include "jit_helpers.hpp"
#include "stencils.hpp"
#include "translation_image.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/memory/guard_page_traps.hpp"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <pthread.h>
#include <vector>
#include <sys/mman.h>
#include <libkern/OSCacheControl.h>
#include <unistd.h>
#include <mach/mach_vm.h>
#include <mach/mach.h>
#include <mach/vm_param.h>

namespace vitreo::cpu::jit {

namespace {

// Per-block precise-RIP metadata. Compilers only prepend immutable nodes; the
// signal handler traverses them with an acquire load and performs no locking or
// allocation. Nodes are unlinked and freed only after the arena admission gate
// is closed and every execution/compile lease has drained.
//
// Storage is one allocation per block: the header, then `site_count`
// interval records, then `flag_count` flag-recovery entries for only the
// sites that elided a flag store. The public JitRipSite carries a 24-byte
// JitFlagRecovery on every site, active on few; copying it verbatim cost
// A browser helper's largest process held 176 MB of host heap at 363 B per block across
// 484k blocks (progress doc 4.3), the largest single per-block item.
//
// The records themselves are compact too, because this table is held for
// every translation in the arena for the process lifetime:
//  - a site is what changed since the one before it (put_rip_site): three
//    bytes for nearly every one. They are only ever read in order, by a
//    fault, so nothing needs to index them;
//  - a flag entry is an 8-byte head plus one u64 per immediate it actually
//    carries (`RipFlagHead::imm_mask`), instead of a 32-byte entry holding
//    two u64 immediates whether or not the operand was an immediate.
// Measured in tests/cpu/test_jit_memory_footprint.cpp on a 10-instruction
// block with 3 elided flag stores: 320 -> 176 bytes.
struct RipFlagHead {
    u16 site;               ///< index into the site array
    u8 flag_op;
    u8 src_reg;
    u8 dst_reg;
    u8 width;
    u8 mode;
    /// bit 0: a u64 src_imm follows; bit 1: dst_imm. Bits 7:2: the
    /// descriptor's rsp_undo as a 6-bit two's-complement value.
    u8 imm_mask;
};
static_assert(sizeof(RipFlagHead) == 8);

/// A number in as few bytes as it needs, seven bits each, low ones first.
[[nodiscard]] inline usize put_number(u8* out, u64 value) noexcept {
    usize n = 0;
    for (; value >= 0x80; value >>= 7) out[n++] = static_cast<u8>(value | 0x80);
    out[n++] = static_cast<u8>(value);
    return n;
}
[[nodiscard]] inline u64 take_number(const u8*& at) noexcept {
    u64 value = 0;
    for (unsigned shift = 0;; shift += 7) {
        const u8 byte = *at++;
        value |= u64{byte & 0x7Fu} << shift;
        if (byte < 0x80 || shift == 63) return value;
    }
}
/// The longest a site can be: two 32-bit numbers and a 64-bit one.
constexpr usize kMaxRipSiteBytes = 5 + 5 + 10;
/// A site after one that ended at host offset @p end with guest RIP @p rip:
/// the gap to it, its length, and the signed step of the RIP.
[[nodiscard]] inline usize put_rip_site(u8* out, u32 end, GuestAddr rip,
                                        u32 host_begin, u32 host_end,
                                        GuestAddr guest_rip) noexcept {
    const i64 step = static_cast<i64>(guest_rip - rip);
    usize n = put_number(out, host_begin - end);
    n += put_number(out + n, host_end - host_begin);
    n += put_number(out + n, static_cast<u64>(step) << 1 ^ static_cast<u64>(step >> 63));
    return n;
}
/// A block's map apart from where its code lies: the header, then the sites,
/// then the flag entries. In a node of the table below for code in the arena,
/// in the tables of the file for code in a translation image.
struct PackedRipMap {
    GuestAddr base_rip{0};      ///< the first site's
    u16 site_count{0};
    u16 flag_count{0};
    u32 site_bytes{0};          ///< of the sites; the flag entries follow
    JitPinMap pins{kNoJitPins};

    [[nodiscard]] const u8* payload() const noexcept {
        return reinterpret_cast<const u8*>(this) + sizeof(PackedRipMap);
    }
    [[nodiscard]] const u8* flag_entries() const noexcept {
        return payload() + site_bytes;
    }
};
static_assert(sizeof(PackedRipMap) == 32 && std::is_trivially_copyable_v<PackedRipMap>);
struct JitRipBlock {
    uintptr_t lo{0};
    JitRipBlock* next{nullptr};
    u32 code_size{0};
    /// Split placement: the second, cold range sits at lo + cold_offset.
    /// Both fit 16 bits because a split block lies inside one 32 KiB window.
    u16 cold_offset{0};
    u16 cold_size{0};           ///< 0: the block is one range
    PackedRipMap map;           ///< its payload follows the node

    /// End of everything the block owns (its cold range, if any).
    [[nodiscard]] uintptr_t hi() const noexcept {
        return cold_size != 0 ? lo + cold_offset + cold_size : lo + code_size;
    }
    [[nodiscard]] bool contains(uintptr_t pc) const noexcept {
        if (pc < lo) return false;
        const uintptr_t off = pc - lo;
        return off < code_size ||
               (off >= cold_offset && off < static_cast<uintptr_t>(cold_offset) + cold_size);
    }
};
static_assert(sizeof(JitRipBlock) == 56, "RIP block header is 56 bytes");
static_assert(offsetof(JitRipBlock, map) + sizeof(PackedRipMap) == sizeof(JitRipBlock));
/// The sites of a block, in order.
class RipSites {
public:
    explicit RipSites(const PackedRipMap& map) noexcept
        : guest_rip(map.base_rip), m_at(map.payload()), m_left(map.site_count) {}
    /// Moves to the next site; false past the last one.
    [[nodiscard]] bool next() noexcept {
        if (m_left == 0) return false;
        --m_left;
        host_begin = host_end + static_cast<u32>(take_number(m_at));
        host_end = host_begin + static_cast<u32>(take_number(m_at));
        const u64 step = take_number(m_at);
        guest_rip += step >> 1 ^ (u64{0} - (step & 1));
        return true;
    }
    u32 host_begin{0};
    u32 host_end{0};
    GuestAddr guest_rip;

private:
    const u8* m_at;
    u32 m_left;
};
static_assert(std::is_trivially_destructible_v<JitRipBlock>,
              "retire frees the raw allocation without a destructor");

/// Bytes a flag entry for @p flags occupies: the head plus each immediate it
/// carries. An immediate is carried when the operand IS an immediate or the
/// field is non-zero, so the reconstruction is bit-exact either way.
[[nodiscard]] inline u8 rip_flag_imm_mask(const JitFlagRecovery& flags) noexcept {
    u8 mask = 0;
    if (!flags.active()) return mask;  // an rsp_undo-only entry: no operands
    if (flags.src_reg == JitFlagRecovery::kImmediate || flags.src_imm != 0) mask |= 1u;
    if (flags.dst_reg == JitFlagRecovery::kImmediate || flags.dst_imm != 0) mask |= 2u;
    return mask;
}
[[nodiscard]] inline u8 rip_undo_bits(i8 rsp_undo) noexcept {
    return static_cast<u8>((static_cast<u8>(rsp_undo) & 0x3Fu) << 2);
}
[[nodiscard]] inline i8 rip_undo_from_head(u8 imm_mask) noexcept {
    // Sign-extend the 6-bit field in bits 7:2.
    return static_cast<i8>(static_cast<i8>(imm_mask & 0xFCu) >> 2);
}
/// RipFlagHead::mode bit 7: one more u64 follows the immediates, holding
/// JitFlagRecovery::xmm_in_v. Every real Mode fits bits 6:0.
constexpr u8 kRipModeXmmPayload = 0x80;
[[nodiscard]] inline usize rip_flag_entry_bytes(u8 imm_mask, u8 mode) noexcept {
    return sizeof(RipFlagHead) +
           sizeof(u64) * (static_cast<usize>(imm_mask & 1u) +
                          static_cast<usize>((imm_mask >> 1) & 1u) +
                          static_cast<usize>((mode & kRipModeXmmPayload) != 0));
}
inline u64 load_u64_unaligned(const u8* p) noexcept {
    u64 v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
inline void store_u64_unaligned(u8* p, u64 v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}
// Nodes are bucketed by the 64 KiB host granule their code STARTS in, and a
// lookup walks the PC's granule plus each earlier granule that a block of the
// largest published span could have started in. One flat list made every
// lookup O(live blocks): 1.6M blocks in a 64-bit title put a pointer chase of
// that length on every JIT fault and on every sampled perf-window helper
// access, which spent most of a 22 s measurement window inside the walk.
// Granules further apart than the table alias to one bucket. That is still
// correct, because a node matches only when its [lo, hi) contains the PC.
constexpr unsigned kRipGranuleShift = 16;
constexpr usize kRipBucketCount = usize{1} << 16;
constexpr usize kRipBucketMask = kRipBucketCount - 1;
std::atomic<JitRipBlock*> g_jit_rip_buckets[kRipBucketCount];
static_assert(std::atomic<JitRipBlock*>::is_always_lock_free,
              "signal-handler RIP-map pointer must be lock-free");
/// Most granules any published block extends past its start granule. It only
/// grows, and it is stored (release) before the node is linked.
std::atomic<uintptr_t> g_jit_rip_max_span{0};
JitLeafLock g_jit_rip_blocks_mutex;

[[nodiscard]] inline std::atomic<JitRipBlock*>& rip_bucket(
    uintptr_t granule) noexcept {
    return g_jit_rip_buckets[granule & kRipBucketMask];
}

/// The map of the block that owns @p host_pc, and where in the block that is.
[[nodiscard]] const PackedRipMap* rip_map_for(uintptr_t host_pc, u32& offset) noexcept {
    if (const void* map = timage::rip_map_for(host_pc, offset)) {
        return static_cast<const PackedRipMap*>(map);
    }
    const uintptr_t granule = host_pc >> kRipGranuleShift;
    const uintptr_t span = g_jit_rip_max_span.load(std::memory_order_acquire);
    for (uintptr_t back = 0; back <= span && back <= granule; ++back) {
        for (const JitRipBlock* block =
                 rip_bucket(granule - back).load(std::memory_order_acquire);
             block != nullptr; block = block->next) {
            if (!block->contains(host_pc)) continue;
            offset = static_cast<u32>(host_pc - block->lo);
            return &block->map;
        }
    }
    return nullptr;
}

} // namespace

/// Largest valid `FlagState::FlagOp` byte. `JitFlagRecovery` carries the enum
/// as a raw byte so the fault interface does not depend on CpuState's headers,
/// so this is the one place the two representations are tied together.
constexpr u8 kMaxFlagOpByte =
    static_cast<u8>(CpuState::FlagOp::Mul64);

namespace {

/// Redo the operation of a `RecomputeDst` record: ADD, SUB, AND, OR and XOR at
/// every width, and IMUL at 32 and 64 bits, whose record keeps the halves of
/// the product instead of the operand @p b. False for any other record.
bool recompute_record(CpuState::FlagOp op, u64 a, u64& b, u64& result) noexcept {
    using F = CpuState::FlagOp;
    switch (op) {
    case F::Add8: case F::Add16: case F::Add32: case F::Add64:
        result = a + b; return true;
    case F::Sub8: case F::Sub16: case F::Sub32: case F::Sub64:
        result = a - b; return true;
    case F::And8: case F::And16: case F::And32: case F::And64:
        result = a & b; return true;
    case F::Or8: case F::Or16: case F::Or32: case F::Or64:
        result = a | b; return true;
    case F::Xor8: case F::Xor16: case F::Xor32: case F::Xor64:
        result = a ^ b; return true;
    case F::Imul32:
        result = static_cast<u64>(static_cast<i64>(static_cast<i32>(a)) *
                                  static_cast<i32>(b));
        b = result;
        return true;
    case F::Imul64: {
        const __int128 product = static_cast<__int128>(static_cast<i64>(a)) *
                                 static_cast<i64>(b);
        result = static_cast<u64>(product);
        b = static_cast<u64>(product >> 64);
        return true;
    }
    default:
        return false;
    }
}

/// A register code an operand of a descriptor may carry.
bool valid_flag_operand(u8 reg) noexcept {
    if (!JitFlagRecovery::names_register(reg)) return true;
    const u8 host = JitFlagRecovery::register_of(reg);
    if (JitFlagRecovery::is_cpu_state_gpr(host)) {
        // AH, CH, DH and BH are the only high bytes there are.
        return (reg & JitFlagRecovery::kHighByte) == 0 ||
               host < JitFlagRecovery::kCpuStateGpr + 4;
    }
    return host < 29;
}

}  // namespace

bool pack_jit_rip_map(u32 code_size, const JitRipSite* sites, u32 site_count,
                      const JitPinMap& pins, u32 cold_offset, u32 cold_size,
                      std::vector<u8>& out) {
    const auto reject = [&](const char* reason) {
        std::fprintf(stderr,
            "[linear-fault] RIP metadata rejected: %s rip=%llx bytes=%u sites=%u\n",
            reason,
            static_cast<unsigned long long>(
                sites != nullptr && site_count != 0 ? sites[0].guest_rip : 0),
            code_size, site_count);
        return false;
    };
    if (code_size == 0 || sites == nullptr || site_count == 0) {
        return reject("empty block or sites");
    }
    if (cold_size != 0 &&
        (cold_offset < code_size ||
         static_cast<u64>(cold_offset) + cold_size >
             std::numeric_limits<u16>::max())) {
        return reject("cold range overlaps or exceeds 16 bits");
    }
    const auto in_block = [&](u32 begin, u32 end) {
        return end <= code_size ||
               (cold_size != 0 && begin >= cold_offset &&
                end <= cold_offset + cold_size);
    };
    u32 previous_end = 0;
    for (u32 i = 0; i < site_count; ++i) {
        const JitRipSite& site = sites[i];
        if (site.host_begin < previous_end || site.host_begin >= site.host_end ||
            !in_block(site.host_begin, site.host_end)) {
            return reject("overlapping or out-of-range instruction sites");
        }
        // A flag-recovery descriptor names host registers that the signal
        // handler will index in the interrupted register file, and a raw
        // `FlagOp` byte it will cast back to the enum. Reject a malformed one
        // HERE, where the caller still gets a false and falls back to keeping
        // the record stores, rather than in the handler, where the only
        // options left are a wrong reconstruction or a crash.
        if (site.flags.rsp_undo < -32 || site.flags.rsp_undo > 31) {
            return reject("rsp undo out of range");
        }
        if ((site.flags.xmm_in_v & 0x8000u) != 0) {
            return reject("xmm register map");
        }
        if (site.flags.active()) {
            if (site.flags.flag_op > kMaxFlagOpByte) return reject("flag opcode");
            if (site.flags.width != 8 && site.flags.width != 16 &&
                site.flags.width != 32 && site.flags.width != 64) return reject("flag width");
            const u8 mode = site.flags.mode & JitFlagRecovery::kModeMask;
            if ((site.flags.mode & ~(JitFlagRecovery::kModeMask |
                                     JitFlagRecovery::kLoopCarried)) != 0 ||
                mode > JitFlagRecovery::MergeCf) {
                return reject("flag recovery mode");
            }
            if (mode == JitFlagRecovery::MergeCf) {
                const auto op = static_cast<CpuState::FlagOp>(site.flags.flag_op);
                const bool wide = op == CpuState::FlagOp::Inc64 ||
                                  op == CpuState::FlagOp::Dec64;
                const bool narrow = op == CpuState::FlagOp::Inc32 ||
                                    op == CpuState::FlagOp::Dec32;
                if (!(wide || narrow) || site.flags.width != (wide ? 64 : 32) ||
                    !JitFlagRecovery::names_register(site.flags.dst_reg)) {
                    return reject("unsupported carry-merge recovery");
                }
                if ((site.flags.mode & JitFlagRecovery::kLoopCarried) != 0) {
                    const JitFlagRecovery last = jit_carried_record(site.flags);
                    u64 value = 0, result = 0;
                    if (last.flag_op > kMaxFlagOpByte ||
                        (last.width != 8 && last.width != 16 && last.width != 32 &&
                         last.width != 64) || !valid_flag_operand(last.dst_reg) ||
                        (last.mode == JitFlagRecovery::RecomputeDst &&
                         (last.dst_reg == JitFlagRecovery::kStored ||
                          last.dst_reg == JitFlagRecovery::kStoredWhole ||
                          !recompute_record(static_cast<CpuState::FlagOp>(last.flag_op), 0,
                                            value, result)))) {
                        return reject("unsupported carried record");
                    }
                }
            }
            // RecomputeDst asks the handler to redo the x86 operation. Only
            // an op it implements may be published in that mode -- otherwise
            // the handler would silently decline to reconstruct, leaving the
            // guest whatever flags the elided store did not write.
            // Its first operand is never `flag_dst`'s: the result goes there.
            u64 b = 0, unused = 0;
            if (mode == JitFlagRecovery::RecomputeDst &&
                (site.flags.dst_reg == JitFlagRecovery::kStored ||
                 site.flags.dst_reg == JitFlagRecovery::kStoredWhole ||
                 !recompute_record(static_cast<CpuState::FlagOp>(site.flags.flag_op),
                                   0, b, unused))) {
                return reject("unsupported flag recomputation");
            }
            if (!valid_flag_operand(site.flags.src_reg)) return reject("flag source register");
            if (!valid_flag_operand(site.flags.dst_reg)) return reject("flag destination register");
        }
        previous_end = site.host_end;
    }
    for (u8 guest = 0; guest < 16; ++guest) {
        const u8 host = pins.host_reg[guest];
        if (host != 0xFF && host >= 29) return reject("pin register");
        if (host == 0xFF) continue;
        for (u8 prior = 0; prior < guest; ++prior) {
            if (pins.host_reg[prior] == host) return reject("duplicate pin register");
        }
    }

    if (site_count > std::numeric_limits<u16>::max()) {
        return reject("too many sites");
    }
    static thread_local std::vector<u8> packed;
    packed.resize(site_count * kMaxRipSiteBytes);
    usize site_bytes = 0;
    {
        u32 end = 0;
        GuestAddr rip = sites[0].guest_rip;
        for (u32 i = 0; i < site_count; ++i) {
            site_bytes += put_rip_site(packed.data() + site_bytes, end, rip,
                                       sites[i].host_begin, sites[i].host_end,
                                       sites[i].guest_rip);
            end = sites[i].host_end;
            rip = sites[i].guest_rip;
        }
    }
    u32 flag_count = 0;
    usize flag_bytes = 0;
    for (u32 i = 0; i < site_count; ++i) {
        if (!sites[i].flags.published()) continue;
        ++flag_count;
        flag_bytes += rip_flag_entry_bytes(
            rip_flag_imm_mask(sites[i].flags),
            sites[i].flags.xmm_in_v != 0 ? kRipModeXmmPayload : u8{0});
    }
    PackedRipMap map;
    map.base_rip = sites[0].guest_rip;
    map.site_count = static_cast<u16>(site_count);
    map.flag_count = static_cast<u16>(flag_count);
    map.site_bytes = static_cast<u32>(site_bytes);
    map.pins = pins;
    const usize at = out.size();
    out.resize(at + sizeof map + site_bytes + flag_bytes);
    std::memcpy(out.data() + at, &map, sizeof map);
    std::memcpy(out.data() + at + sizeof map, packed.data(), site_bytes);
    u8* cursor = out.data() + at + sizeof map + site_bytes;
    for (u32 i = 0; i < site_count; ++i) {
        const JitFlagRecovery& flags = sites[i].flags;
        if (!flags.published()) continue;
        const u8 imm_mask = rip_flag_imm_mask(flags);
        const bool xmm = flags.xmm_in_v != 0;
        RipFlagHead head{static_cast<u16>(i), flags.flag_op, flags.src_reg,
                         flags.dst_reg, flags.width,
                         static_cast<u8>(flags.mode |
                                         (xmm ? kRipModeXmmPayload : u8{0})),
                         static_cast<u8>(imm_mask | rip_undo_bits(flags.rsp_undo))};
        std::memcpy(cursor, &head, sizeof(head));
        cursor += sizeof(head);
        if (imm_mask & 1u) {
            store_u64_unaligned(cursor, flags.src_imm);
            cursor += sizeof(u64);
        }
        if (imm_mask & 2u) {
            store_u64_unaligned(cursor, flags.dst_imm);
            cursor += sizeof(u64);
        }
        if (xmm) {
            store_u64_unaligned(cursor, flags.xmm_in_v);
            cursor += sizeof(u64);
        }
    }
    return true;
}

bool packed_rip_map_fits(const u8* at, usize available) noexcept {
    PackedRipMap map;
    if (available < sizeof map) return false;
    std::memcpy(&map, at, sizeof map);
    return map.site_count != 0 &&
           available - sizeof map >=
               u64{map.site_bytes} + u64{map.flag_count} * sizeof(RipFlagHead);
}

bool publish_jit_rip_block(uintptr_t code, u32 code_size,
                           const JitRipSite* sites, u32 site_count,
                           const JitPinMap& pins, u32 cold_offset,
                           u32 cold_size) {
    static thread_local std::vector<u8> packed;
    packed.clear();
    if (code == 0 || !pack_jit_rip_map(code_size, sites, site_count, pins, cold_offset,
                                       cold_size, packed)) {
        return false;
    }
    void* raw = ::operator new(offsetof(JitRipBlock, map) + packed.size(), std::nothrow);
    if (raw == nullptr) return false;
    auto* block = new (raw) JitRipBlock{};
    block->lo = code;
    block->code_size = code_size;
    block->cold_offset = static_cast<u16>(cold_offset);
    block->cold_size = static_cast<u16>(cold_size);
    std::memcpy(static_cast<u8*>(raw) + offsetof(JitRipBlock, map), packed.data(),
                packed.size());

    const uintptr_t first = block->lo >> kRipGranuleShift;
    const uintptr_t span = ((block->hi() - 1) >> kRipGranuleShift) - first;
    std::lock_guard<JitLeafLock> lock(g_jit_rip_blocks_mutex);
    if (span > g_jit_rip_max_span.load(std::memory_order_relaxed)) {
        g_jit_rip_max_span.store(span, std::memory_order_release);
    }
    std::atomic<JitRipBlock*>& head = rip_bucket(first);
    block->next = head.load(std::memory_order_relaxed);
    head.store(block, std::memory_order_release);
    return true;
}

bool jit_fault_metadata_for_pc(uintptr_t host_pc,
                               JitFaultMetadata& out) noexcept {
    u32 offset = 0;
    const PackedRipMap* const map = rip_map_for(host_pc, offset);
    if (map == nullptr) return false;
    out.pins = map->pins;
    out.has_guest_rip = false;
    out.flags = JitFlagRecovery{};
    out.block_rip = map->base_rip;
    RipSites site(*map);
    for (u32 i = 0; site.next(); ++i) {
        if (offset >= site.host_begin && offset < site.host_end) {
            out.guest_rip = site.guest_rip;
            out.has_guest_rip = true;
            // Entries are in site order and variable-length; walk
            // them until the site index passes ours.
            const u8* cursor = map->flag_entries();
            for (u32 k = 0; k < map->flag_count; ++k) {
                RipFlagHead head;
                std::memcpy(&head, cursor, sizeof(head));
                if (head.site > i) break;
                const u8* imm = cursor + sizeof(head);
                if (head.site == i) {
                    out.flags.flag_op = head.flag_op;
                    out.flags.src_reg = head.src_reg;
                    out.flags.dst_reg = head.dst_reg;
                    out.flags.width = head.width;
                    out.flags.mode = static_cast<u8>(head.mode & ~kRipModeXmmPayload);
                    out.flags.rsp_undo = rip_undo_from_head(head.imm_mask);
                    if (head.imm_mask & 1u) {
                        out.flags.src_imm = load_u64_unaligned(imm);
                        imm += sizeof(u64);
                    }
                    if (head.imm_mask & 2u) {
                        out.flags.dst_imm = load_u64_unaligned(imm);
                        imm += sizeof(u64);
                    }
                    if (head.mode & kRipModeXmmPayload) {
                        out.flags.xmm_in_v = static_cast<u16>(load_u64_unaligned(imm));
                    }
                    break;
                }
                cursor += rip_flag_entry_bytes(head.imm_mask, head.mode);
            }
            return true;
        }
        if (offset < site.host_begin) break;
    }
    return true;
}

bool jit_guest_rip_for_pc(uintptr_t host_pc, GuestAddr& guest_rip) noexcept {
    JitFaultMetadata metadata{};
    if (!jit_fault_metadata_for_pc(host_pc, metadata) ||
        !metadata.has_guest_rip) {
        return false;
    }
    guest_rip = metadata.guest_rip;
    return true;
}

JitFlagRecovery jit_carried_record(const JitFlagRecovery& fr) noexcept {
    JitFlagRecovery last{};
    last.src_reg = fr.src_reg;
    last.src_imm = fr.src_imm;
    if (fr.dst_imm == 0) {   // 0 - 1 borrows, 1 - 1 does not
        last.flag_op = static_cast<u8>(CpuState::FlagOp::Sub32);
        last.mode = JitFlagRecovery::RecomputeDst;
        last.src_imm = 1;
        last.dst_imm = fr.src_imm != 0 ? 0 : 1;
        return last;
    }
    last.flag_op = static_cast<u8>(fr.dst_imm);
    last.width = static_cast<u8>(fr.dst_imm >> 8);
    last.dst_reg = static_cast<u8>(fr.dst_imm >> 16);
    last.mode = ((fr.dst_imm >> 24) & 1u) != 0 ? JitFlagRecovery::RecomputeDst
                                               : JitFlagRecovery::DirectDst;
    return last;
}

bool jit_rebuild_flag_record(const JitFlagRecovery& fr, u64 src_value,
                             u64 dst_value, CpuState& cpu) noexcept {
    if (!fr.active()) return false;
    const u64 mask = fr.width >= 64 ? ~u64{0} : (u64{1} << fr.width) - 1;
    const auto operand = [&](u8 reg, u64 value, u64 imm, u64 stored) -> u64 {
        if (reg == JitFlagRecovery::kStoredWhole) return stored;
        if (reg == JitFlagRecovery::kImmediate) return imm & mask;
        if (reg == JitFlagRecovery::kStored) value = stored;
        else if ((reg & JitFlagRecovery::kHighByte) != 0) value >>= 8;
        // An immediate beside a register is what the record packs above the
        // operand: a shift's count.
        return (value & mask) | imm;
    };
    u64 src = operand(fr.src_reg, src_value, fr.src_imm, cpu.flag_src);
    u64 dst = operand(fr.dst_reg, dst_value, fr.dst_imm, cpu.flag_dst);
    const u8 mode = fr.mode & JitFlagRecovery::kModeMask;
    if (mode == JitFlagRecovery::MergeCf) {
        // The record INC/DEC would have published (the JIT's own packing,
        // which FlagState materializes): flag_src = (CF << 32) | original at
        // 32 bits, CF << 32 alone at 64 (the original is derived from the
        // result there), flag_dst = the result. The inherited CF is still
        // CpuState's (see MergeCf), so it is read before anything is written.
        const u64 cf = cpu.lazy_cf() ? 1u : 0u;
        switch (static_cast<CpuState::FlagOp>(fr.flag_op)) {
        case CpuState::FlagOp::Inc32:
            src = (cf << 32) | static_cast<u32>(static_cast<u32>(dst) - 1u);
            break;
        case CpuState::FlagOp::Dec32:
            src = (cf << 32) | static_cast<u32>(static_cast<u32>(dst) + 1u);
            break;
        case CpuState::FlagOp::Inc64:
        case CpuState::FlagOp::Dec64:
            src = cf << 32;
            break;
        default:
            return false;
        }
    }
    if (mode == JitFlagRecovery::RecomputeDst) {
        // CMP and TEST discard their result, so nothing holds flag_dst. Both
        // inputs survive instead -- neither operand is written -- and the
        // result is recomputed here from the op. Only the ops the producer is
        // allowed to elide appear; publication rejects anything else, and the
        // refusal is a belt-and-braces stop rather than a silently wrong
        // record.
        const u64 a = dst;
        if (!recompute_record(static_cast<CpuState::FlagOp>(fr.flag_op), a, src, dst))
            return false;
        dst &= mask;
    }
    cpu.flag_src = src;
    cpu.flag_dst = dst;
    cpu.flag_op = static_cast<CpuState::FlagOp>(fr.flag_op);
    // Elision is offered only for ops that define every arithmetic flag, so
    // no NZCV claim or CF/OF overlay from an earlier instruction can still be
    // live at this point -- the same reasoning that lets
    // `discard_lazy_flags` drop them for a full-flag writer.
    cpu.nzcv_kind = 0;
    cpu.nzcv_bits = 0;
    cpu.cf_overlay = 0;
    cpu.of_overlay = 0;
    return true;
}

bool jit_flag_recovery_for_guest_rip(uintptr_t block_pc, GuestAddr guest_rip,
                                     JitFaultMetadata& out) noexcept {
    u32 offset = 0;
    const PackedRipMap* const map = rip_map_for(block_pc, offset);
    if (map == nullptr) return false;
    out.pins = map->pins;
    out.guest_rip = guest_rip;
    out.has_guest_rip = false;
    out.flags = JitFlagRecovery{};
    // A guest RIP appears at most once among a block's sites. Each
    // flag entry names its site; scan them in order and stop at the
    // first whose site carries this RIP.
    const u8* cursor = map->flag_entries();
    RipSites site(*map);
    u32 seen = 0;
    for (u32 k = 0; k < map->flag_count; ++k) {
        RipFlagHead head;
        std::memcpy(&head, cursor, sizeof(head));
        while (seen <= head.site && site.next()) ++seen;
        if (site.guest_rip == guest_rip) {
            const u8* imm = cursor + sizeof(head);
            out.has_guest_rip = true;
            out.flags.flag_op = head.flag_op;
            out.flags.src_reg = head.src_reg;
            out.flags.dst_reg = head.dst_reg;
            out.flags.width = head.width;
            // By RIP there is no PC, so no xmm_in_v: that map is
            // only true at the PCs of the interval itself.
            out.flags.mode = static_cast<u8>(head.mode & ~kRipModeXmmPayload);
            out.flags.rsp_undo = rip_undo_from_head(head.imm_mask);
            if (head.imm_mask & 1u) {
                out.flags.src_imm = load_u64_unaligned(imm);
                imm += sizeof(u64);
            }
            if (head.imm_mask & 2u) {
                out.flags.dst_imm = load_u64_unaligned(imm);
            }
            return true;
        }
        cursor += rip_flag_entry_bytes(head.imm_mask, head.mode);
    }
    return true;
}

void retire_jit_rip_range(uintptr_t lo, uintptr_t hi) noexcept {
    if (lo >= hi) return;
    std::lock_guard<JitLeafLock> lock(g_jit_rip_blocks_mutex);
    // A block wholly inside [lo, hi) starts in one of these granules. Past
    // kRipBucketCount granules every bucket is visited exactly once.
    const uintptr_t first = lo >> kRipGranuleShift;
    const uintptr_t granules = ((hi - 1) >> kRipGranuleShift) - first + 1;
    const usize visits =
        granules < kRipBucketCount ? static_cast<usize>(granules)
                                   : kRipBucketCount;
    for (usize g = 0; g < visits; ++g) {
        std::atomic<JitRipBlock*>& head = rip_bucket(first + g);
        JitRipBlock* kept = nullptr;
        JitRipBlock* node = head.load(std::memory_order_relaxed);
        while (node != nullptr) {
            JitRipBlock* const next = node->next;
            if (node->lo >= lo && node->hi() <= hi) {
                ::operator delete(static_cast<void*>(node));
            } else {
                node->next = kept;
                kept = node;
            }
            node = next;
        }
        head.store(kept, std::memory_order_release);
    }
}

} // namespace vitreo::cpu::jit
