// SPDX-License-Identifier: LGPL-2.1-only
// Included inside vitreo::cpu::jit in jit_finalize.cpp. This is a placement
// optimization. Serialized blocks and the compiler's buffer stay unmodified.
namespace shared_body {
namespace {

// Match only audited, position-independent forms of the snapshot emitter.
// Use the encoders as the source of instruction bits. X30 holds the private
// PC, X16 holds a scalar argument until its ADD. Neither can be observed by
// other instructions. Rejecting an immediate that resembles a register is OK.
bool plain(u32 w, bool entry, bool argument_live) {
    using namespace arm64;
    const u8 d = w & 31, n = (w >> 5) & 31, m = (w >> 16) & 31;
    const auto reserved = [=](u8 r) { return r == 30 || (argument_live && r == 16); };
    // The two source fields of MOVK are immediate bits.
    if (!entry && !reserved(d) &&
        w == movk_x(d, (w >> 5) & 65535, ((w >> 21) & 3) * 16)) return true;
    // An access on the stack window: LDAPUR / STLUR of a general register, or
    // LDUR / STUR Q, through X17. What looks like a third register is part of
    // the displacement.
    if (!entry && n == StackWindowPlan::kAnchor &&
        (((w & 0x3F200C00u) == 0x19000000u && !reserved(d)) ||
         (w & 0xFFA00C00u) == 0x3C800000u))
        return true;
    if (reserved(d) || reserved(n) || reserved(m)) return false;
    const u32 imm = (w >> 10) & 4095;
    if (!entry && (w == sxtw_x(d, n) || w == mul_x(d, n, m)))
        return true;
    if (w == mov_x(d, m) || w == mov_w(d, m) || w == add_x_imm(d, n, imm) ||
        w == sub_x_imm(d, n, imm) || w == lsr_x_imm(d, n, (w >> 16) & 63) ||
        w == sub_x(d, n, m) || w == add_x(d, n, m))
        return true;
    // JitContext is always mapped: the stack window's bounds.
    if (n == REG_JIT_CTX && !reserved((w >> 10) & 31) &&
        w == ldp_x_off(d, (w >> 10) & 31, n, (w >> 15) & 63))
        return true;
    // The words replaced by the entry must have no fault/exit edge.
    if (entry) return false;
    const u32 shift = (w >> 10) & 63;
    const u32 bits = (w >> 16) & 31;
    const u32 literal = (w >> 5) & 65535;
    if (w == movz_w(d, literal) || w == movz_x(d, literal, 0) ||
        w == add_x_lsl(d, n, m, shift) || w == adds_w(d, n, m) ||
        w == subs_w_imm(d, n, imm) || w == subs_x_imm(d, n, imm) ||
        w == add_w_imm(d, n, imm) || w == and_w(d, n, m) ||
        w == and_w_imm(d, n, kFieldReadMask) ||
        w == eor_w(d, n, m) || w == eor_x(d, n, m) || w == eor_x_lsr(d, n, m, shift) ||
        w == uxtb_w(d, n) || w == lsr_w_imm(d, n, bits) ||
        w == asr_w_imm(d, n, bits) || w == lsl_w_imm(d, n, (32 - bits) & 31) ||
        w == ands_w_lsl(d, n, m, shift & 31) ||
        (((w >> 16) & 63) <= shift &&
         w == ubfx_x(d, n, (w >> 16) & 63, shift + 1 - ((w >> 16) & 63))) || w == fmov_s_from_w(d, n) ||
        w == ins_v_gpr(d, 2, n, VS_S))
        return true;
    if (w == orr_x(d, n, m) || w == subs_x(d, n, m) ||
        w == ldrb_reg(d, n, m) || w == ldrh_reg(d, n, m) || w == ldr_x_uoff(d, n, imm) ||
        w == str_x_uoff(d, n, imm) || w == str_w_uoff(d, n, imm) ||
        w == strb_uoff(d, n, imm) || w == str_q_uoff(d, n, imm) ||
        w == ldapr_w(d, n) || w == ldapr_x(d, n) ||
        w == ldar_w(d, n) || w == ldar_x(d, n) ||
        w == stlr_w(d, n) || w == stlr_x(d, n))
        return true;
    const u8 second = (w >> 10) & 31;
    const i64 off = (w >> 15) & 63;
    return !reserved(second) &&
           (w == stp_x_off(d, second, n, off) || w == ldp_x_off(d, second, n, off));
}

// A taken edge goes back to the private branch itself. Rechecking the
// condition is safe because ADD (without S) and BR preserve NZCV and the
// tested register. Thus even a later private link patch stays authoritative.
u32 exit_branch(u32 word, i64 bytes, bool argument_live) {
    using namespace arm64;
    const u8 t = word & 31;
    const u32 no19 = word & ~(((1u << 19) - 1) << 5);
    if (no19 == b_cond(t & 15, 0)) return b_cond(t & 15, bytes);
    if (t == 30 || (argument_live && t == 16)) return 0;
    if (no19 == cbnz_x(t, 0)) return cbnz_x(t, bytes);
    if (no19 == cbz_x(t, 0)) return cbz_x(t, bytes);
    const u32 no14 = word & ~(((1u << 14) - 1) << 5);
    const u32 bit = ((word >> 19) & 31) | ((word >> 26) & 32);
    if (no14 == tbnz(t, bit, 0)) return tbnz(t, bit, bytes);
    if (no14 == tbz(t, bit, 0)) return tbz(t, bit, bytes);
    return 0;
}

// A scratch register used by guards or rematerialization is free
// only until the first potential mention, including pair registers.
// Cold exits resume permanently in the ordinary private implementation.
bool touches(u32 w, u8 reg) {
    using namespace arm64;
    const u8 d = w & 31, n = (w >> 5) & 31;
    if (d == reg) return true;
    if (w == movz_w(d, (w >> 5) & 65535) ||
        w == movz_x(d, (w >> 5) & 65535, 0)) return false;
    if (n == reg) return true;
    if (w == lsl_w_imm(d, n, (32 - ((w >> 16) & 31)) & 31)) return false;
    const i64 off = (w >> 15) & 63;
    return ((w >> 16) & 31) == reg || w == stp_x_off(d, reg, n, off) ||
           w == ldp_x_off(d, reg, n, off);
}

// The direct and private entries each need three instructions. Only the
// private entry reads the instruction words. Both arrive at the identical
// first mapped instruction with X30 naming its private counterpart.
constexpr u32 kEntryWords = 3;
constexpr u32 kBindings = 2 * kEntryWords;
struct Body {
    static constexpr u32 capacity = 160;
    u64 generation{};
    u32* code{};
    u32 size{}, repeats{};
    // Preserve an audited private encoding for a vectorizable comparison
    // before repeating the scalar instruction-by-instruction proof.
    u32 source[capacity]{}, mask[capacity]{};
    u32 address{}, add{}, count{};
    bool same(const u32* in, u32 n) const {
        if (!code || n != count || !((in[add] >> 10) & 4095)) return false;
        u32 difference = 0;
        for (u32 i = 0; i < n; ++i)
            difference |= (in[i] ^ source[i]) & mask[i];
        return difference == 0;
    }
    u32 words[capacity + kBindings]{};
};

/// A thread's bodies, each allocated with the first use of its slot: most
/// threads finalize few blocks.
template <usize N>
using Bodies = std::array<std::unique_ptr<Body>, N>;

/// The body of @p slot, or nullptr when it cannot be allocated.
Body* body_of(std::unique_ptr<Body>& slot) {
    if (!slot) slot.reset(new (std::nothrow) Body);
    return slot.get();
}

u32* publish(u32* caller, u64 generation, const u32* words, u32 count, u32 total, u32 prelude) {
    const auto index = JitCodeArena::arena_chunk_index(caller);
    if (index >= kChunks) return nullptr;
    for (auto& site : sites[index]) {
        uintptr_t empty = 0;
        if (!site.start.compare_exchange_strong(empty, kReserved)) continue;
        const usize bytes = total * sizeof(u32);
        auto* p = static_cast<u32*>(JitCodeArena::alloc_far_branch(caller, generation, bytes));
        if (!p) {
            site.start.store(0, std::memory_order_release);
            return nullptr;
        }
        // Already in write_placed_code's MAP_JIT write scope and arena lease.
        std::memcpy(p, words, bytes);
        sys_icache_invalidate(p, bytes);
        site.words = count;
        site.start.store(reinterpret_cast<uintptr_t>(p + prelude), std::memory_order_release);
        return p;
    }
    return nullptr;
}

void bind(const Body& b, u32* base, u32 start, u32 prelude, u32 address_word, u32 argument,
          u64* direct) {
    using namespace arm64;
    const u32 jump = prelude ? 1 : 2;
    const auto displacement = reinterpret_cast<intptr_t>(b.code) - reinterpret_cast<intptr_t>(base);
    const auto private_entry = prelude ? kEntryWords : 0u;
    const auto delta = displacement + (i64(private_entry) - jump) * static_cast<i64>(sizeof(u32));
    if (delta < -(1ll << 27) || delta >= (1ll << 27)) return;
    base[0] = adr_x(30, 0);
    if (!prelude) base[1] = movz_w(16, argument);
    base[jump] = b_imm(delta);
    // A signed byte displacement from the private entry fits in 32
    // bits by the branch range above. The nonzero ADD immediate also
    // distinguishes this descriptor from a plain slot.
    if (direct && !start && prelude) {
        const u64 literal = (base[address_word] >> 5) & 65535;
        *direct = static_cast<u32>(displacement) | (u64{argument} << 32) | (literal << 44);
    }
}

void place_transfer(u32* base, u32 head, u32 terminal, u64 ret, u64 target, u64 generation,
                    u64& descriptor, bool call, u64 pin, u32& site) {
    using namespace arm64;
    // A direct jump adds no word of its own: `terminal` may be `head`.
    if (head < 1 || head > 64 || terminal > head || ret >> 48) return;
    constexpr u32 prelude = 2;
    static_assert(Body::capacity >= prelude + 64 + 11 + 16 * 2 + 4);
    u32 data[Body::capacity]{};
    u32* words = data + prelude;
    data[0] = lsr_x_imm(16, 3, 32);
    u32 n = head;
    u32 exits[16], count = 0;
    bool arg_live = call;
    // Bind only one low halfword. Any other literal, including the
    // high halfword of the return PC, participates in exact comparison.
    int bind = -1;
    if (call) {
        for (u32 z = 0; z < terminal; ++z) {
            const auto w = base[z];
            const auto d = w & 31;
            if (touches(w, 4)) return;
            if (d >= 30 || d == 16 || d == 4) continue;
            if (w == movz_x(d, (w >> 5) & 65535, 0) || w == movz_w(d, (w >> 5) & 65535)) bind = z;
        }
    }
    if (bind >= 0)
        data[1] = ldr_w_uoff(4, 30, bind);
    else
        data[1] = nop();
    for (u32 i = 0; i < head; ++i) {
        const auto w = base[i];
        const u8 d = w & 31;
        if (i >= terminal && arg_live && i + 2 < head && d < 30 && d != 16 &&
            w == movz_x(d, ret & 65535, 0) && base[i + 1] == movk_x(d, (ret >> 16) & 65535, 16) &&
            base[i + 2] == movk_x(d, (ret >> 32) & 65535, 32)) {
            words[i] = mov_w(d, 16);
            words[i + 1] = nop();
            words[i + 2] = base[i + 2];
            i += 2;
            arg_live = false;
        } else if (int(i) == bind) {
            words[i] = ubfx_w(d, 4, 5, 16);
        } else if (exit_branch(w, 4, arg_live)) {
            if (count == 16) return;
            exits[count++] = i;
        } else {
            if (!plain(w, false, arg_live) &&
                !(d != 30 && d != 16 &&
                  (w == movz_w(d, (w >> 5) & 65535) || w == movz_x(d, (w >> 5) & 65535, 0))))
                return;
            words[i] = w;
        }
    }
    if (arg_live) return;
    // Require exactly the backward counted layout emitted by
    // jit_direct_link.cpp. Rejoin the original guard on a generation
    // miss and its TBNZ on a capped hop (never count the hop twice).
    if ((base[head + 3] & ~(0x7ffffu << 5)) != cbnz_w(3, 0) ||
        base[head] != ldr_w_uoff(17, 20, offsetof(JitContext, link_generation) / 4) ||
        base[head + 1] != movz_w(3, 0) || base[head + 2] != eor_w(3, 3, 17) ||
        base[head + 4] != add_w_imm(22, 22, 1) ||
        (base[head + 5] & ~(16383u << 5)) != tbnz(22, 12, 0))
        return;
    words[n++] = base[head];
    words[n++] = base[head + 1];
    words[n++] = base[head + 2];
    words[n++] = cbnz_w(3, 16);
    words[n++] = base[head + 4];
    words[n++] = tbnz(22, 12, 16);
    words[n++] = b_imm(4);
    words[n++] = add_x_imm(30, 30, head * 4);
    words[n++] = br(30);
    words[n++] = add_x_imm(30, 30, (head + 5) * 4);
    words[n++] = br(30);
    for (u32 q = 0; q < count; q++) {
        auto i = exits[q];
        words[i] = exit_branch(base[i], (n - i) * 4, false);
        words[n++] = add_x_imm(30, 30, i * 4);
        words[n++] = br(30);
    }
    // The island has its own patch slot. Never alias calls to
    // different destinations or targets with different pin layouts.
    words[n++] = static_cast<u32>(target);
    words[n++] = target >> 32;
    words[n++] = static_cast<u32>(pin);
    words[n++] = pin >> 32;
    static thread_local Bodies<64> cache;
    Body* const body =
        body_of(cache[(target ^ (target >> 9) ^ head ^ (words[0] >> 5)) % std::size(cache)]);
    if (!body) return;
    auto& b = *body;
    if (b.generation != generation || b.size != n + prelude ||
        std::memcmp(data, b.words, (n + prelude) * 4) != 0) {
        b.generation = generation;
        b.size = n + prelude;
        b.repeats = 1;
        b.code = nullptr;
        std::copy_n(data, n + prelude, b.words);
        return;
    }
    if (!b.code && ++b.repeats == 4) {
        b.code = publish(base, generation, data, head, n + prelude, prelude);
        if (b.code) {
            // The island grows down from the end of this very chunk.
            // DirectLinkMeta offsets are unsigned, relative to private code.
            const auto offset = reinterpret_cast<intptr_t>(b.code + prelude + head + 1) -
                                reinterpret_cast<intptr_t>(base);
            if (offset <= 0 || offset > INT32_MAX) {
                b.code = nullptr;
                return;
            }
            site = static_cast<u32>(offset);
        }
    }
    if (!b.code) return;
    const i64 diff = reinterpret_cast<intptr_t>(b.code) - reinterpret_cast<intptr_t>(base);
    if (diff != static_cast<i32>(diff)) return;
    descriptor = static_cast<u32>(diff) | (ret << 32);
}

void place(u32* code, u32 terminal, u32 limit, u64 generation, u64* direct) {
    using namespace arm64;
    // Per-instance address materialization stays before the shared entry.
    u32 start = 0;
    while (start < terminal) {
        const u32 w = code[start];
        const u32 hw = ((w >> 21) & 3) * 16;
        const u32 imm = (w >> 5) & 65535;
        if (w != movz_x(w & 31, imm, hw) && w != movk_x(w & 31, imm, hw)) break;
        ++start;
    }
    u32 last = terminal;
    while (last < limit && last - start < Body::capacity && code[last] != br(16))
        ++last;
    if (last >= limit || last - start >= Body::capacity || code[last] != br(16)) return;
    auto* base = code + start;
    const u32 count = last - start + 1;
    if (count < 17) return;
    static thread_local Bodies<32> cache;
    Body* const body = body_of(cache[(count + base[0]) % std::size(cache)]);
    if (!body) return;
    auto& b = *body;
    if (b.generation == generation && b.same(base, count)) {
        bind(b, base, start, b.address ? kBindings : 0, b.address, (base[b.add] >> 10) & 4095,
             direct);
        return;
    }
    u32 storage[Body::capacity * 2 + kBindings];
    u32* words = storage + kBindings;
    u32 address_word = 0, argument_word = 0;
    // Scratch registers that may carry the literal, first choice first.
    constexpr u8 kCarriers[] = {8, 4, 5};
    bool taken[std::size(kCarriers)] = {};
    const auto carrier = [&]() -> u8 {
        for (usize c = 0; c < std::size(kCarriers); ++c)
            if (!taken[c]) return kCarriers[c];
        return 0;
    };
    u8 literal_reg = 0;
    u32 end = count, argument = 0;
    for (u32 i = 0; i + 1 < count; ++i) {
        const u32 w = base[i];
        const u8 d = w & 31, n = (w >> 5) & 31;
        const u32 imm = (w >> 10) & 4095;
        // For an embedded wide literal, bind just its low halfword.
        // Keep every MOVK exact. UBFX zero-extends like the original MOVZ.
        // A guarded prologue can consume X8 before the embedded address.
        // X4 and X5 are scratch too. Keep X16 intact until the arithmetic use.
        if (!address_word && carrier() && i >= 3 && d < 30 && (argument || d != 16) &&
            w == movz_x(d, (w >> 5) & 65535, 0) &&
            base[i + 1] == movk_x(d, (base[i + 1] >> 5) & 65535, 16)) {
            address_word = i;
            literal_reg = carrier();
            words[i] = ubfx_w(d, literal_reg, 5, 16);
            continue;
        }
        if (!argument && i >= 3 && imm && w == add_w_imm(d, n, imm)) {
            if (n == 16 || n >= 30 || d >= 30) return;
            if (address_word == 0) {
                for (usize c = 0; c < std::size(kCarriers); ++c)
                    taken[c] |= n == kCarriers[c] || d == kCarriers[c];
            }
            argument = imm;
            argument_word = i;
            words[i] = add_w(d, n, 16);
        } else if (const u32 branch = exit_branch(w, (end - i) * 4, !argument)) {
            if (i < 3 || end + 2 > Body::capacity * 2) return;
            for (usize c = 0; c < std::size(kCarriers); ++c)
                taken[c] |= (w & 31) == kCarriers[c];
            words[i] = branch;
            words[end++] = add_x_imm(30, 30, i * 4);
            words[end++] = br(30);
        } else {
            if (!plain(w, i < 2, !argument)) return;
            if (!address_word) {
                for (usize c = 0; c < std::size(kCarriers); ++c)
                    taken[c] |= touches(w, kCarriers[c]);
            }
            words[i] = w;
        }
    }
    if (!argument) return;
    words[count - 1] = br(16);
    // X3 from the matching L1 way supplies both immediates. Keep
    // the halfword at bit 5, exactly where the MOVZ carries it.
    // The private path still works after L1 eviction or a cold refill.
    const u32 prelude = address_word ? kBindings : 0;
    if (address_word) {
        storage[0] = ubfx_x(16, 3, 32, 12);
        storage[1] = lsr_x_imm(literal_reg, 3, 39);
        storage[2] = b_imm((kEntryWords + 1) * sizeof(u32));
        storage[3] = ldr_w_uoff(16, 30, argument_word);
        storage[4] = ubfx_w(16, 16, 10, 12);
        storage[5] = ldr_w_uoff(literal_reg, 30, address_word);
    } else if (!plain(base[2], true, true)) {
        return;
    }
    const auto* entry = words - prelude;
    const u32 key_size = count + prelude;

    // The appended exit pairs are a pure function of branch positions.
    // Generation identifies a single chunk, including across address reuse.

    if (b.generation != generation || b.size != key_size ||
        std::memcmp(entry, b.words, key_size * sizeof(u32)) != 0) {
        b.generation = generation;
        b.size = key_size;
        b.repeats = 1;
        b.code = nullptr;
        std::copy_n(entry, key_size, b.words);
        return;
    }
    if (!b.code && ++b.repeats == 3) {
        b.code = publish(base, generation, entry, count, end + prelude, prelude);
        if (b.code) {
            b.address = address_word;
            b.add = argument_word;
            b.count = count;
            std::copy_n(base, count, b.source);
            // Ignore just the two bound immediates and the displacement
            // of private exits. Branch kind, register, condition and bit
            // index must still match. Zero and -4 encode all displacement
            // bits clear and set respectively.
            std::fill_n(b.mask, count, ~0u);
            for (u32 j = 3; j + 1 < count; ++j) {
                if (j == argument_word)
                    b.mask[j] = ~(4095u << 10);
                else if (j == address_word)
                    b.mask[j] = ~(65535u << 5);
                else {
                    const u32 zero = exit_branch(base[j], 0, j < argument_word);
                    if (zero) b.mask[j] = ~(zero ^ exit_branch(base[j], -4, j < argument_word));
                }
            }
        }
    }
    if (!b.code) return;
    bind(b, base, start, prelude, address_word, argument, direct);
}
} // namespace
} // namespace shared_body