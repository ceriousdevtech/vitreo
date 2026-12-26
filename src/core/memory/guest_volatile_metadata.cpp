// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include "guest_volatile_metadata.hpp"

#include "guest_memory.hpp"
#include "page_mark_memo.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>

namespace vitreo {

namespace {

// IMAGE_LOAD_CONFIG_DIRECTORY64 (Windows SDK 10.0.26100 winnt.h): the
// VolatileMetadataPointer field, a VA.
constexpr u32 kVolatileMetadataPointerOffset = 0x100;
constexpr u32 kRecordMinSize = 24;  // six u32 fields
// A sanity bound: no real image lists more than a few hundred thousand
// accesses, and a corrupt size must not make the loader allocate gigabytes.
constexpr u32 kMaxTableBytes = 64u << 20;

using ReadFn = std::function<bool(u32 rva, void* dst, usize n)>;

bool parse_core(const ReadFn& read, GuestAddr base, u32 image_size, u32 lc_rva,
                u32 lc_size, VolatileMetadataModule& out, std::string& why) {
    out = VolatileMetadataModule{};
    const auto in_image = [&](u64 rva, u64 n) {
        return rva <= image_size && n <= image_size - rva;
    };
    if (lc_rva == 0 || lc_size == 0) {
        why = "no load config";
        return false;
    }
    u32 size = 0;
    if (!in_image(lc_rva, 4) || !read(lc_rva, &size, 4)) {
        why = "load config unreadable";
        return false;
    }
    // The directory's own Size field says which fields exist.
    if (size < kVolatileMetadataPointerOffset + 8 ||
        !in_image(lc_rva, kVolatileMetadataPointerOffset + 8)) {
        why = "load config predates VolatileMetadataPointer";
        return false;
    }
    u64 va = 0;
    if (!read(lc_rva + kVolatileMetadataPointerOffset, &va, 8)) {
        why = "load config unreadable";
        return false;
    }
    if (va == 0) {
        why = "no volatile metadata";
        return false;
    }
    // A VA in the mapped (relocated) image.
    if (va < base || va - base > image_size) {
        why = "VolatileMetadataPointer outside the image";
        return false;
    }
    const u32 rec = static_cast<u32>(va - base);
    u32 f[6]{};
    if (!in_image(rec, sizeof f) || !read(rec, f, sizeof f)) {
        why = "volatile metadata record outside the image";
        return false;
    }
    if (f[0] < kRecordMinSize) {
        why = "volatile metadata record too small";
        return false;
    }
    const u32 at = f[2], at_bytes = f[3], rt = f[4], rt_bytes = f[5];
    if (at_bytes % 4 != 0 || rt_bytes % 8 != 0) {
        why = "volatile metadata table size is not whole entries";
        return false;
    }
    if (at_bytes > kMaxTableBytes || rt_bytes > kMaxTableBytes) {
        why = "volatile metadata table too large";
        return false;
    }
    if ((at_bytes != 0 && !in_image(at, at_bytes)) ||
        (rt_bytes != 0 && !in_image(rt, rt_bytes))) {
        why = "volatile metadata table outside the image";
        return false;
    }
    std::vector<u32> accesses(at_bytes / 4);
    std::vector<u32> raw_ranges(rt_bytes / 4);
    if ((at_bytes != 0 && !read(at, accesses.data(), at_bytes)) ||
        (rt_bytes != 0 && !read(rt, raw_ranges.data(), rt_bytes))) {
        why = "volatile metadata table unreadable";
        return false;
    }
    for (const u32 a : accesses) {
        if (a >= image_size) {
            why = "volatile access outside the image";
            return false;
        }
    }
    std::vector<std::pair<u32, u32>> ranges;
    ranges.reserve(raw_ranges.size() / 2);
    for (usize i = 0; i + 1 < raw_ranges.size(); i += 2) {
        const u32 r = raw_ranges[i], n = raw_ranges[i + 1];
        if (n == 0) continue;
        if (!in_image(r, n)) {
            why = "volatile info range outside the image";
            return false;
        }
        ranges.emplace_back(r, n);
    }
    std::sort(accesses.begin(), accesses.end());
    accesses.erase(std::unique(accesses.begin(), accesses.end()), accesses.end());
    std::sort(ranges.begin(), ranges.end());
    std::vector<std::pair<u32, u32>> merged;
    for (const auto& [r, n] : ranges) {
        if (!merged.empty() &&
            static_cast<u64>(merged.back().first) + merged.back().second >= r) {
            const u64 end = std::max<u64>(static_cast<u64>(merged.back().first) +
                                              merged.back().second,
                                          static_cast<u64>(r) + n);
            merged.back().second = static_cast<u32>(end - merged.back().first);
        } else {
            merged.emplace_back(r, n);
        }
    }
    out.base = base;
    out.end = base + image_size;
    out.ranges = std::move(merged);
    out.accesses = std::move(accesses);
    return true;
}

}  // namespace

bool parse_volatile_metadata(const GuestMemory& memory, GuestAddr base, u32 image_size,
                             u32 load_config_rva, u32 load_config_size,
                             VolatileMetadataModule& out, std::string& why) {
    const ReadFn read = [&](u32 rva, void* dst, usize n) {
        return memory.read_bytes(base + rva, static_cast<Byte*>(dst), n).is_ok();
    };
    return parse_core(read, base, image_size, load_config_rva, load_config_size, out, why);
}

bool parse_volatile_metadata_bytes(std::span<const u8> image, GuestAddr base,
                                   u32 load_config_rva, u32 load_config_size,
                                   VolatileMetadataModule& out, std::string& why) {
    const ReadFn read = [&](u32 rva, void* dst, usize n) {
        if (rva > image.size() || n > image.size() - rva) return false;
        std::memcpy(dst, image.data() + rva, n);
        return true;
    };
    return parse_core(read, base, static_cast<u32>(std::min<usize>(image.size(), ~u32{0})),
                      load_config_rva, load_config_size, out, why);
}

namespace {
constexpr unsigned kVmPageShift = 12;
using MarkMemo = PageMarkMemo<GuestVolatileMetadata>;
}  // namespace

void GuestVolatileMetadata::register_module(VolatileMetadataModule module) {
    if (module.end <= module.base) return;
    auto entry = std::make_shared<Entry>();
    const u64 pages = ((module.end - module.base) + (u64{1} << kVmPageShift) - 1) >> kVmPageShift;
    entry->modified_words = static_cast<usize>((pages + 63) / 64);
    entry->modified = std::make_unique<std::atomic<u64>[]>(entry->modified_words);
    for (usize i = 0; i < entry->modified_words; ++i) {
        entry->modified[i].store(0, std::memory_order_relaxed);
    }
    entry->module = std::move(module);
    const GuestAddr base = entry->module.base, end = entry->module.end;
    std::unique_lock lock(m_mutex);
    std::erase_if(m_modules, [&](const auto& m) {
        return m->module.base < end && base < m->module.end;
    });
    const auto at = std::lower_bound(
        m_modules.begin(), m_modules.end(), base,
        [](const auto& m, GuestAddr b) { return m->module.base < b; });
    m_modules.insert(at, std::move(entry));
    m_layout.store(next_registry_layout_id(), std::memory_order_release);
}

void GuestVolatileMetadata::unregister_overlapping(GuestAddr addr, usize size) {
    if (size == 0) return;
    std::unique_lock lock(m_mutex);
    const GuestAddr end = addr + size;
    std::erase_if(m_modules, [&](const auto& m) {
        return m->module.base < end && addr < m->module.end;
    });
    m_layout.store(next_registry_layout_id(), std::memory_order_release);
}

void GuestVolatileMetadata::note_modified(GuestAddr addr, usize size) noexcept {
    const bool everything = addr == 0 && size == 0;
    if (!everything && size == 0) return;
    const bool one_page = MarkMemo::single_page(addr, size);
    const u64 layout = m_layout.load(std::memory_order_acquire);
    if (layout == 0) return;  // no module was ever registered
    if (one_page && MarkMemo::done(layout, addr)) return;
    std::shared_lock lock(m_mutex);
    bool settled = one_page;
    for (const auto& e : m_modules) {
        const GuestAddr base = e->module.base, end = e->module.end;
        settled = settled && MarkMemo::settles(addr, base, end);
        GuestAddr lo = base, hi = end;
        if (!everything) {
            lo = std::max(addr, base);
            hi = std::min<GuestAddr>(addr + size, end);
            if (lo >= hi) continue;
        }
        const usize first = static_cast<usize>((lo - base) >> kVmPageShift);
        const usize last = static_cast<usize>((hi - 1 - base) >> kVmPageShift);
        for (usize p = first; p <= last; ++p) {
            e->modified[p / 64].fetch_or(u64{1} << (p % 64), std::memory_order_release);
        }
    }
    if (settled) MarkMemo::remember(m_layout.load(std::memory_order_relaxed), addr);
}

bool GuestVolatileMetadata::relaxed(GuestAddr insn, u32 length) const noexcept {
    if (length == 0) return false;
    std::shared_lock lock(m_mutex);
    const auto it = std::upper_bound(
        m_modules.begin(), m_modules.end(), insn,
        [](GuestAddr a, const auto& m) { return a < m->module.base; });
    if (it == m_modules.begin()) return false;
    const Entry& e = **std::prev(it);
    const VolatileMetadataModule& m = e.module;
    if (insn < m.base || insn >= m.end || length > m.end - insn) return false;
    const u64 rva = insn - m.base;
    const u64 last = rva + length;  // exclusive
    // Wholly inside one (merged) info range.
    const auto r = std::upper_bound(
        m.ranges.begin(), m.ranges.end(), rva,
        [](u64 v, const std::pair<u32, u32>& range) { return v < range.first; });
    if (r == m.ranges.begin()) return false;
    const auto& range = *std::prev(r);
    if (last > static_cast<u64>(range.first) + range.second) return false;
    // No listed volatile access starts inside the instruction.
    const auto a = std::lower_bound(m.accesses.begin(), m.accesses.end(), rva);
    if (a != m.accesses.end() && *a < last) return false;
    // Its bytes are still the file's.
    for (u64 p = rva >> kVmPageShift; p <= (last - 1) >> kVmPageShift; ++p) {
        if (e.modified[p / 64].load(std::memory_order_acquire) & (u64{1} << (p % 64))) {
            return false;
        }
    }
    return true;
}

bool GuestVolatileMetadata::empty() const noexcept {
    std::shared_lock lock(m_mutex);
    return m_modules.empty();
}

}  // namespace vitreo
