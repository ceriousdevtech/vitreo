// SPDX-License-Identifier: LGPL-2.1-only
/// @file rtl_bitmap.cpp
/// @brief ntdll's RTL bitmap routines (see the header).

#include "winapi/system/ntdll/rtl_bitmap.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>

namespace vitreo::winapi::rtl_bitmap {

namespace {

u32 word_count(u32 size) { return (size + 31) / 32; }

/// The length of the run of bits equal to @p value that starts at @p at.
u32 run_length(const Bitmap& b, u32 at, bool value) {
    u32 n = 0;
    while (at + n < b.size && b.test(at + n) == value) ++n;
    return n;
}

bool range_is(const Bitmap& b, u32 start, u32 length, bool value) {
    if (length == 0 || start >= b.size || length > b.size - start) return false;
    for (u32 i = 0; i < length; ++i)
        if (b.test(start + i) != value) return false;
    return true;
}

/// RtlFind{Clear,Set}Bits: from the hint to the end, then from the start
/// (Learn RtlFindClearBits: the search wraps back up to HintIndex).
u32 find_run(const Bitmap& b, u32 number, u32 hint, bool value) {
    if (hint >= b.size) hint = 0;
    // A zero-length request answers the hint rounded down to its byte
    // (measured: every NumberToFind=0 case of rtl_bitmap_probe).
    if (number == 0) return hint & ~7u;
    if (number > b.size) return kNotFound;
    for (u32 s = hint; s + number <= b.size; ++s)
        if (range_is(b, s, number, value)) return s;
    for (u32 s = 0; s < hint && s + number <= b.size; ++s)
        if (range_is(b, s, number, value)) return s;
    return kNotFound;
}

}  // namespace

void clear_all(Bitmap& b) {
    for (u32 i = 0; i < word_count(b.size); ++i) b.words[i] = 0;
}

void set_all(Bitmap& b) {
    for (u32 i = 0; i < word_count(b.size); ++i) b.words[i] = 0xFFFFFFFFu;
}

void clear_bits(Bitmap& b, u32 start, u32 count) {
    for (u32 i = 0; i < count; ++i) b.put(start + i, false);
}

void set_bits(Bitmap& b, u32 start, u32 count) {
    for (u32 i = 0; i < count; ++i) b.put(start + i, true);
}

bool are_bits_clear(const Bitmap& b, u32 start, u32 length) { return range_is(b, start, length, false); }
bool are_bits_set(const Bitmap& b, u32 start, u32 length) { return range_is(b, start, length, true); }

u32 find_clear_bits(const Bitmap& b, u32 number, u32 hint) { return find_run(b, number, hint, false); }
u32 find_set_bits(const Bitmap& b, u32 number, u32 hint) { return find_run(b, number, hint, true); }

u32 find_clear_bits_and_set(Bitmap& b, u32 number, u32 hint) {
    const u32 at = find_run(b, number, hint, false);
    if (at != kNotFound) set_bits(b, at, number);
    return at;
}

u32 find_set_bits_and_clear(Bitmap& b, u32 number, u32 hint) {
    const u32 at = find_run(b, number, hint, true);
    if (at != kNotFound) clear_bits(b, at, number);
    return at;
}

u32 number_of_set_bits(const Bitmap& b) {
    u32 n = 0;
    for (u32 i = 0; i < b.size; ++i) n += b.test(i) ? 1 : 0;
    return n;
}

u32 number_of_clear_bits(const Bitmap& b) { return b.size - number_of_set_bits(b); }

u32 find_longest_run_clear(const Bitmap& b, u32& start) {
    u32 best = 0;
    start = 0;   // written even when there is no clear run (measured)
    for (u32 i = 0; i < b.size;) {
        if (b.test(i)) {
            ++i;
            continue;
        }
        const u32 n = run_length(b, i, false);
        if (n > best) {
            best = n;
            start = i;
        }
        i += n;
    }
    return best;
}

u32 find_next_forward_run_clear(const Bitmap& b, u32 from, u32& start) {
    for (u32 i = from; i < b.size; ++i) {
        if (!b.test(i)) {
            start = i;
            return run_length(b, i, false);
        }
    }
    // No run: StartingRunIndex is where the search ended (measured).
    start = std::max(from, b.size);
    return 0;
}

u32 find_last_backward_run_clear(const Bitmap& b, u32 from, u32& start) {
    if (from >= b.size) {   // measured: no run, StartingRunIndex = FromIndex
        start = from;
        return 0;
    }
    i64 i = from;
    while (i >= 0 && b.test(static_cast<u32>(i))) --i;
    if (i < 0) {
        start = 0;
        return 0;
    }
    const u32 end = static_cast<u32>(i);
    while (i >= 0 && !b.test(static_cast<u32>(i))) --i;
    start = static_cast<u32>(i + 1);
    return end - start + 1;
}

namespace {

/// The clear runs in the order Windows reports them when it is not asked
/// for the longest ones (measured, rtl_bitmap_probe FindClearRuns b=0):
/// byte by byte, first the run that ends in the byte (it may have begun in
/// earlier bytes), then the runs wholly inside the byte, longest first
/// (ties by position); a run reaching the byte's top bit carries on into
/// the next byte. Bits at or past SizeOfBitMap count as set.
std::vector<Run> clear_runs_bytewise(const Bitmap& b, u32 max_runs) {
    std::vector<Run> out;
    bool pending = false;
    u32 pending_start = 0;
    const u32 bytes = (b.size + 7) / 8;
    const auto clear = [&](u32 bit) { return bit < b.size && !b.test(bit); };
    for (u32 byte = 0; byte < bytes && out.size() < max_runs; ++byte) {
        const u32 base = byte * 8;
        u32 bit = 0;
        // The run that reaches into this byte from below, or starts at bit 0.
        if (clear(base)) {
            const u32 start = pending ? pending_start : base;
            while (bit < 8 && clear(base + bit)) ++bit;
            if (bit == 8) {   // the whole byte: it continues
                pending = true;
                pending_start = start;
                continue;
            }
            out.push_back({start, base + bit - start});
            pending = false;
            if (out.size() == max_runs) break;
        } else if (pending) {
            out.push_back({pending_start, base - pending_start});
            pending = false;
            if (out.size() == max_runs) break;
        }
        // Runs inside the byte; one reaching bit 7 becomes pending.
        std::vector<Run> inner;
        while (bit < 8) {
            if (!clear(base + bit)) {
                ++bit;
                continue;
            }
            const u32 s = bit;
            while (bit < 8 && clear(base + bit)) ++bit;
            if (bit == 8) {
                pending = true;
                pending_start = base + s;
            } else {
                inner.push_back({base + s, bit - s});
            }
        }
        std::stable_sort(inner.begin(), inner.end(),
                         [](const Run& x, const Run& y) { return x.length > y.length; });
        for (const Run& r : inner) {
            if (out.size() == max_runs) break;
            out.push_back(r);
        }
    }
    if (pending && out.size() < max_runs) out.push_back({pending_start, b.size - pending_start});
    return out;
}

}  // namespace

std::vector<Run> find_clear_runs(const Bitmap& b, u32 max_runs, bool longest) {
    if (!longest) return clear_runs_bytewise(b, max_runs);
    std::vector<Run> all;
    for (u32 i = 0; i < b.size;) {
        if (b.test(i)) {
            ++i;
            continue;
        }
        const u32 n = run_length(b, i, false);
        all.push_back({i, n});
        if (!longest && all.size() == max_runs) break;
        i += n;
    }
    if (longest) {
        std::stable_sort(all.begin(), all.end(), [](const Run& x, const Run& y) { return x.length > y.length; });
        if (all.size() > max_runs) all.resize(max_runs);
    }
    return all;
}

u32 number_of_bits_in_range(const Bitmap& b, u32 start, u32 length, bool set) {
    if (length == 0 || start >= b.size || length > b.size - start) return kNotFound;
    u32 n = 0;
    for (u32 i = 0; i < length; ++i) n += b.test(start + i) == set ? 1 : 0;
    return n;
}

void copy_bitmap(const Bitmap& source, Bitmap& destination, u32 target_bit) {
    for (u32 i = 0; i < source.size; ++i) {
        const u64 to = static_cast<u64>(target_bit) + i;
        if (to >= destination.words.size() * 32ull) break;
        destination.put(static_cast<u32>(to), source.test(i));
    }
}

void extract_bitmap(const Bitmap& source, Bitmap& destination, u32 source_bit, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        const u64 from = static_cast<u64>(source_bit) + i;
        if (from >= source.words.size() * 32ull || i >= destination.words.size() * 32ull) break;
        destination.put(i, source.test(static_cast<u32>(from)));
    }
}

u64 length_current_clear_run_forward(const Bitmap& b, u64 from, u64 limit) {
    u64 n = 0;
    while (n < limit && from + n < b.size && !b.test(static_cast<u32>(from + n))) ++n;
    return n;
}

u64 length_current_clear_run_backward(const Bitmap& b, u64 from, u64 limit) {
    if (limit == 0) return 0;
    u64 n = 1;
    while (n < limit && n <= from && from - n < b.size && !b.test(static_cast<u32>(from - n))) ++n;
    return n;
}

i8 find_least_significant_bit(u64 v) { return v == 0 ? -1 : static_cast<i8>(std::countr_zero(v)); }
i8 find_most_significant_bit(u64 v) { return v == 0 ? -1 : static_cast<i8>(63 - std::countl_zero(v)); }

namespace {

/// The guest RTL_BITMAP at @p header: its size and words.
struct GuestBitmap {
    GuestAddr buffer = 0;
    Bitmap bits;
};

bool load(Marshaler& m, GuestAddr header, GuestBitmap& out, bool ex = false) {
    if (header == 0) return false;
    if (ex) {
        // RTL_BITMAP_EX { ULONG64 SizeOfBitMap; PULONG64 Buffer; }
        const auto size = m.memory().read_u64(header);
        if (size.is_err()) return false;
        if (size.value() > 0xFFFFFFFFull) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!Rtl*Ex: a bitmap of 2^32 bits or more\n");
            }
            return false;
        }
        out.bits.size = static_cast<u32>(size.value());
        out.buffer = static_cast<GuestAddr>(m.memory().read_u64(header + 8).value_or(0));
    } else {
        const auto size = m.memory().read_u32(header);
        if (size.is_err()) return false;
        out.bits.size = size.value();
        if (m.cpu_is_64bit()) out.buffer = static_cast<GuestAddr>(m.memory().read_u64(header + 8).value_or(0));
        else out.buffer = m.memory().read_u32(header + 4).value_or(0);
    }
    const u32 words = word_count(out.bits.size);
    out.bits.words.assign(words, 0);
    for (u32 i = 0; i < words; ++i) {
        const auto w = m.memory().read_u32(out.buffer + i * 4);
        if (w.is_err()) return false;
        out.bits.words[i] = w.value();
    }
    return true;
}

void store(Marshaler& m, const GuestBitmap& g) {
    for (u32 i = 0; i < g.bits.words.size(); ++i) (void)m.memory().write_u32(g.buffer + i * 4, g.bits.words[i]);
}

}  // namespace

static void add_bit_scans(DllExports& e) {
    // CCHAR RtlFind{Least,Most}SignificantBit(ULONGLONG): two stack slots on x86.
    const auto u64_arg = [](Marshaler& m) -> u64 {
        if (m.cpu_is_64bit()) return m.arg(0);
        return (m.arg(0) & 0xFFFFFFFFull) | (m.arg(1) << 32);
    };
    e.entries.push_back({"RtlFindLeastSignificantBit", 0, [u64_arg](Marshaler& m) {
        m.set_return(static_cast<u8>(find_least_significant_bit(u64_arg(m))));
    }, 8});
    e.entries.push_back({"RtlFindMostSignificantBit", 0, [u64_arg](Marshaler& m) {
        m.set_return(static_cast<u8>(find_most_significant_bit(u64_arg(m))));
    }, 8});
    e.entries.push_back({"RtlNumberOfSetBitsUlongPtr", 0, [](Marshaler& m) {
        const u64 v = m.cpu_is_64bit() ? m.arg(0) : (m.arg(0) & 0xFFFFFFFFull);
        m.set_return(static_cast<u64>(std::popcount(v)));
    }, 4});
}

DllExports make_exports(bool is_64bit) {
    DllExports e;
    // VOID RtlInitializeBitMap(PRTL_BITMAP, PULONG Buffer, ULONG SizeOfBitMap)
    e.entries.push_back({"RtlInitializeBitMap", 0, [](Marshaler& m) {
        const GuestAddr h = m.arg_ptr(0);
        (void)m.memory().write_u32(h, static_cast<u32>(m.arg(2)));
        if (m.cpu_is_64bit()) (void)m.memory().write_u64(h + 8, m.arg_ptr(1));
        else (void)m.memory().write_u32(h + 4, static_cast<u32>(m.arg_ptr(1)));
        m.set_return(0);
    }, 12});
    const auto mutate = [&e](const char* name, u16 bytes, auto fn) {
        e.entries.push_back({name, 0, [fn](Marshaler& m) {
            GuestBitmap g;
            if (!load(m, m.arg_ptr(0), g)) {
                m.set_return(0);
                return;
            }
            const u64 r = fn(m, g.bits);
            store(m, g);
            m.set_return(r);
        }, bytes});
    };
    const auto query = [&e](const char* name, u16 bytes, auto fn) {
        e.entries.push_back({name, 0, [fn](Marshaler& m) {
            GuestBitmap g;
            if (!load(m, m.arg_ptr(0), g)) {
                m.set_return(0);
                return;
            }
            m.set_return(fn(m, g.bits));
        }, bytes});
    };
    mutate("RtlClearAllBits", 4, [](Marshaler&, Bitmap& b) -> u64 { clear_all(b); return 0; });
    mutate("RtlSetAllBits", 4, [](Marshaler&, Bitmap& b) -> u64 { set_all(b); return 0; });
    mutate("RtlClearBit", 8, [](Marshaler& m, Bitmap& b) -> u64 {
        const u32 n = static_cast<u32>(m.arg(1));
        if (n < b.words.size() * 32) b.put(n, false);
        return 0;
    });
    mutate("RtlSetBit", 8, [](Marshaler& m, Bitmap& b) -> u64 {
        const u32 n = static_cast<u32>(m.arg(1));
        if (n < b.words.size() * 32) b.put(n, true);
        return 0;
    });
    query("RtlTestBit", 8, [](Marshaler& m, Bitmap& b) -> u64 {
        const u32 n = static_cast<u32>(m.arg(1));
        return n < b.words.size() * 32 && b.test(n) ? 1 : 0;
    });
    mutate("RtlClearBits", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        const u32 s = static_cast<u32>(m.arg(1)), c = static_cast<u32>(m.arg(2));
        if (c <= b.words.size() * 32 && s <= b.words.size() * 32 - c) clear_bits(b, s, c);
        return 0;
    });
    mutate("RtlSetBits", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        const u32 s = static_cast<u32>(m.arg(1)), c = static_cast<u32>(m.arg(2));
        if (c <= b.words.size() * 32 && s <= b.words.size() * 32 - c) set_bits(b, s, c);
        return 0;
    });
    query("RtlAreBitsClear", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        return are_bits_clear(b, static_cast<u32>(m.arg(1)), static_cast<u32>(m.arg(2)));
    });
    query("RtlAreBitsSet", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        return are_bits_set(b, static_cast<u32>(m.arg(1)), static_cast<u32>(m.arg(2)));
    });
    query("RtlFindClearBits", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        return find_clear_bits(b, static_cast<u32>(m.arg(1)), static_cast<u32>(m.arg(2)));
    });
    query("RtlFindSetBits", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        return find_set_bits(b, static_cast<u32>(m.arg(1)), static_cast<u32>(m.arg(2)));
    });
    mutate("RtlFindClearBitsAndSet", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        return find_clear_bits_and_set(b, static_cast<u32>(m.arg(1)), static_cast<u32>(m.arg(2)));
    });
    mutate("RtlFindSetBitsAndClear", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        return find_set_bits_and_clear(b, static_cast<u32>(m.arg(1)), static_cast<u32>(m.arg(2)));
    });
    query("RtlNumberOfClearBits", 4, [](Marshaler&, Bitmap& b) -> u64 { return number_of_clear_bits(b); });
    query("RtlNumberOfSetBits", 4, [](Marshaler&, Bitmap& b) -> u64 { return number_of_set_bits(b); });
    query("RtlFindLongestRunClear", 8, [](Marshaler& m, Bitmap& b) -> u64 {
        u32 start = 0;
        const u32 n = find_longest_run_clear(b, start);
        if (m.arg_ptr(1) != 0) (void)m.memory().write_u32(m.arg_ptr(1), start);
        return n;
    });
    query("RtlFindNextForwardRunClear", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        u32 start = 0;
        const u32 n = find_next_forward_run_clear(b, static_cast<u32>(m.arg(1)), start);
        if (m.arg_ptr(2) != 0) (void)m.memory().write_u32(m.arg_ptr(2), start);
        return n;
    });
    query("RtlFindLastBackwardRunClear", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        u32 start = 0;
        const u32 n = find_last_backward_run_clear(b, static_cast<u32>(m.arg(1)), start);
        if (m.arg_ptr(2) != 0) (void)m.memory().write_u32(m.arg_ptr(2), start);
        return n;
    });
    // ULONG RtlFindClearRuns(PRTL_BITMAP, PRTL_BITMAP_RUN, ULONG, BOOLEAN)
    query("RtlFindClearRuns", 16, [](Marshaler& m, Bitmap& b) -> u64 {
        const GuestAddr runs = m.arg_ptr(1);
        const auto found = find_clear_runs(b, static_cast<u32>(m.arg(2)), (m.arg(3) & 0xFF) != 0);
        for (usize i = 0; i < found.size(); ++i) {
            (void)m.memory().write_u32(runs + i * 8, found[i].start);
            (void)m.memory().write_u32(runs + i * 8 + 4, found[i].length);
        }
        return found.size();
    });
    // ULONG RtlNumberOf{Set,Clear}BitsInRange(PRTL_BITMAP, ULONG Start, ULONG Length)
    query("RtlNumberOfSetBitsInRange", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        return number_of_bits_in_range(b, static_cast<u32>(m.arg(1)), static_cast<u32>(m.arg(2)), true);
    });
    query("RtlNumberOfClearBitsInRange", 12, [](Marshaler& m, Bitmap& b) -> u64 {
        return number_of_bits_in_range(b, static_cast<u32>(m.arg(1)), static_cast<u32>(m.arg(2)), false);
    });
    // VOID RtlInterlocked{Set,Clear}BitRun(PRTL_BITMAP, ULONG Start, ULONG Count):
    // each ULONG of the run is updated with one atomic OR / AND.
    const auto interlocked = [&e](const char* name, bool set, bool ex) {
        e.entries.push_back({name, 0, [set, ex](Marshaler& m) {
            GuestBitmap g;
            if (!load(m, m.arg_ptr(0), g, ex)) {
                m.set_return(0);
                return;
            }
            const u64 start = ex ? m.arg(1) : static_cast<u32>(m.arg(1));
            const u64 count = ex ? m.arg(2) : static_cast<u32>(m.arg(2));
            const u64 limit = g.bits.words.size() * 32ull;
            if (count > limit || start > limit - count) {
                m.set_return(0);
                return;
            }
            for (u64 bit = start; bit < start + count;) {
                const u64 word = bit / 32;
                u32 mask = 0;
                for (; bit < start + count && bit / 32 == word; ++bit) mask |= 1u << (bit % 32);
                const GuestAddr at = g.buffer + static_cast<GuestAddr>(word * 4);
                if (Byte* p = m.memory().host_ptr_store(at, 4); p != nullptr) {
                    std::atomic_ref<u32> cell(*reinterpret_cast<u32*>(p));
                    if (set) cell.fetch_or(mask, std::memory_order_seq_cst);
                    else cell.fetch_and(~mask, std::memory_order_seq_cst);
                } else {
                    const u32 old = m.memory().read_u32(at).value_or(0);
                    (void)m.memory().write_u32(at, set ? (old | mask) : (old & ~mask));
                }
            }
            m.set_return(0);
        }, static_cast<u16>(ex ? 0 : 12)});
    };
    interlocked("RtlInterlockedSetBitRun", true, false);
    interlocked("RtlInterlockedClearBitRun", false, false);
    // VOID RtlCopyBitMap(PRTL_BITMAP Source, PRTL_BITMAP Destination, ULONG TargetBit)
    e.entries.push_back({"RtlCopyBitMap", 0, [](Marshaler& m) {
        GuestBitmap src, dst;
        if (load(m, m.arg_ptr(0), src) && load(m, m.arg_ptr(1), dst)) {
            copy_bitmap(src.bits, dst.bits, static_cast<u32>(m.arg(2)));
            store(m, dst);
        }
        m.set_return(0);
    }, 12});
    // VOID RtlExtractBitMap(PRTL_BITMAP Source, PRTL_BITMAP Destination, ULONG SourceBit, ULONG NumberOfBits)
    e.entries.push_back({"RtlExtractBitMap", 0, [](Marshaler& m) {
        GuestBitmap src, dst;
        if (load(m, m.arg_ptr(0), src) && load(m, m.arg_ptr(1), dst)) {
            extract_bitmap(src.bits, dst.bits, static_cast<u32>(m.arg(2)), static_cast<u32>(m.arg(3)));
            store(m, dst);
        }
        m.set_return(0);
    }, 16});

    // The *Ex forms (x64 ntdll only): RTL_BITMAP_EX and ULONG64 operands.
    if (!is_64bit) {
        add_bit_scans(e);
        return e;
    }
    constexpr u64 kNotFoundEx = ~0ull;
    const auto widen = [](u32 r) -> u64 { return r == kNotFound ? kNotFoundEx : r; };
    e.entries.push_back({"RtlInitializeBitMapEx", 0, [](Marshaler& m) {
        const GuestAddr h = m.arg_ptr(0);
        (void)m.memory().write_u64(h, m.arg(2));
        (void)m.memory().write_u64(h + 8, m.arg_ptr(1));
        m.set_return(0);
    }, 0});
    const auto ex_mutate = [&e](const char* name, auto fn) {
        e.entries.push_back({name, 0, [fn](Marshaler& m) {
            GuestBitmap g;
            if (!load(m, m.arg_ptr(0), g, true)) {
                m.set_return(0);
                return;
            }
            const u64 r = fn(m, g.bits);
            store(m, g);
            m.set_return(r);
        }, 0});
    };
    const auto in_words = [](const Bitmap& b, u64 bit) { return bit < b.words.size() * 32ull; };
    ex_mutate("RtlClearAllBitsEx", [](Marshaler&, Bitmap& b) -> u64 { clear_all(b); return 0; });
    ex_mutate("RtlSetAllBitsEx", [](Marshaler&, Bitmap& b) -> u64 { set_all(b); return 0; });
    ex_mutate("RtlClearBitEx", [in_words](Marshaler& m, Bitmap& b) -> u64 {
        if (in_words(b, m.arg(1))) b.put(static_cast<u32>(m.arg(1)), false);
        return 0;
    });
    ex_mutate("RtlSetBitEx", [in_words](Marshaler& m, Bitmap& b) -> u64 {
        if (in_words(b, m.arg(1))) b.put(static_cast<u32>(m.arg(1)), true);
        return 0;
    });
    ex_mutate("RtlTestBitEx", [in_words](Marshaler& m, Bitmap& b) -> u64 {
        return in_words(b, m.arg(1)) && b.test(static_cast<u32>(m.arg(1))) ? 1 : 0;
    });
    ex_mutate("RtlClearBitsEx", [](Marshaler& m, Bitmap& b) -> u64 {
        const u64 s = m.arg(1), c = m.arg(2), lim = b.words.size() * 32ull;
        if (c <= lim && s <= lim - c) clear_bits(b, static_cast<u32>(s), static_cast<u32>(c));
        return 0;
    });
    ex_mutate("RtlSetBitsEx", [](Marshaler& m, Bitmap& b) -> u64 {
        const u64 s = m.arg(1), c = m.arg(2), lim = b.words.size() * 32ull;
        if (c <= lim && s <= lim - c) set_bits(b, static_cast<u32>(s), static_cast<u32>(c));
        return 0;
    });
    const auto clamp = [](u64 v) { return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<u32>(v); };
    ex_mutate("RtlAreBitsClearEx", [clamp](Marshaler& m, Bitmap& b) -> u64 {
        return are_bits_clear(b, clamp(m.arg(1)), clamp(m.arg(2)));
    });
    ex_mutate("RtlFindClearBitsEx", [clamp, widen](Marshaler& m, Bitmap& b) -> u64 {
        return widen(find_clear_bits(b, clamp(m.arg(1)), clamp(m.arg(2))));
    });
    ex_mutate("RtlFindSetBitsEx", [clamp, widen](Marshaler& m, Bitmap& b) -> u64 {
        return widen(find_set_bits(b, clamp(m.arg(1)), clamp(m.arg(2))));
    });
    ex_mutate("RtlFindClearBitsAndSetEx", [clamp, widen](Marshaler& m, Bitmap& b) -> u64 {
        return widen(find_clear_bits_and_set(b, clamp(m.arg(1)), clamp(m.arg(2))));
    });
    ex_mutate("RtlFindSetBitsAndClearEx", [clamp, widen](Marshaler& m, Bitmap& b) -> u64 {
        return widen(find_set_bits_and_clear(b, clamp(m.arg(1)), clamp(m.arg(2))));
    });
    ex_mutate("RtlNumberOfClearBitsEx", [](Marshaler&, Bitmap& b) -> u64 { return number_of_clear_bits(b); });
    ex_mutate("RtlNumberOfSetBitsEx", [](Marshaler&, Bitmap& b) -> u64 { return number_of_set_bits(b); });
    interlocked("RtlInterlockedClearBitRunEx", false, true);
    ex_mutate("RtlLengthCurrentClearRunForwardEx", [](Marshaler& m, Bitmap& b) -> u64 {
        return length_current_clear_run_forward(b, m.arg(1), m.arg(2));
    });
    ex_mutate("RtlLengthCurrentClearRunBackwardEx", [](Marshaler& m, Bitmap& b) -> u64 {
        return length_current_clear_run_backward(b, m.arg(1), m.arg(2));
    });

    add_bit_scans(e);
    return e;
}

}  // namespace vitreo::winapi::rtl_bitmap
