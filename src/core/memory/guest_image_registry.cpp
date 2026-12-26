// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include <vitreo/hash.hpp>
#include <atomic>
#include "guest_image_registry.hpp"
#include "page_mark_memo.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace vitreo {

namespace {
using MarkMemo = PageMarkMemo<GuestImageRegistry>;

/// The image-free range this thread last looked up, valid while the registry
/// still carries the layout id it was read under.
struct ImageGap {
    u64 layout{0};
    GuestAddr lo{0};
    GuestAddr hi{0};
};
constinit thread_local ImageGap t_gap;
}  // namespace

u64 GuestImageRegistry::identity_from_file(std::span<const u8> file,
                                           u32 size_of_headers,
                                           GuestAddr preferred_base) noexcept {
    u64 h = kFnv1a64OffsetBasis;
    const auto mix = [&](const void* p, usize n) { h = fnv1a64_bytes(p, n, h); };
    const usize headers = std::min<usize>(file.size(), size_of_headers);
    mix(file.data(), headers);
    const u64 size = file.size();
    mix(&size, sizeof size);
    mix(&preferred_base, sizeof preferred_base);
    return h;
}

void GuestImageRegistry::refresh_bounds_locked() noexcept {
    GuestAddr lo = ~GuestAddr{0};
    GuestAddr hi = 0;
    for (const auto& e : m_images) {
        lo = std::min(lo, e->image.base);
        hi = std::max(hi, e->image.end);
    }
    m_lo.store(lo, std::memory_order_relaxed);
    m_hi.store(hi, std::memory_order_relaxed);
    m_count.store(m_images.size(), std::memory_order_release);
    m_layout.store(next_registry_layout_id(), std::memory_order_release);
}

void GuestImageRegistry::register_image(const GuestImageIdentity& image) {
    if (image.end <= image.base) return;
    auto entry = std::make_shared<Entry>();
    entry->image = image;
    const usize pages =
        static_cast<usize>(((image.end - image.base) + (GuestAddr{1} << kPageShift) - 1) >>
                           kPageShift);
    entry->words = (pages + 63) / 64;
    entry->modified = std::make_unique<std::atomic<u64>[]>(entry->words);
    for (usize i = 0; i < entry->words; ++i) {
        entry->modified[i].store(0, std::memory_order_relaxed);
    }
    std::unique_lock lock(m_mutex);
    std::erase_if(m_images, [&](const std::shared_ptr<Entry>& e) {
        return e->image.base < image.end && image.base < e->image.end;
    });
    const auto at = std::lower_bound(
        m_images.begin(), m_images.end(), image.base,
        [](const std::shared_ptr<Entry>& e, GuestAddr base) { return e->image.base < base; });
    m_images.insert(at, std::move(entry));
    refresh_bounds_locked();
}

namespace {
std::atomic<GuestImageRegistry::ModifiedListener> g_modified_listener{nullptr};
void tell_listener(GuestAddr addr, usize size) noexcept {
    if (auto l = g_modified_listener.load(std::memory_order_acquire)) {
        if (addr == 0 && size == 0) {
            l(0, ~u64{0});
        } else {
            l(addr, addr + size);
        }
    }
}
}  // namespace

void GuestImageRegistry::set_modified_listener(ModifiedListener listener) noexcept {
    g_modified_listener.store(listener, std::memory_order_release);
}

void GuestImageRegistry::note_modified(GuestAddr addr, usize size) noexcept {
    // Record the write before notifying. A concurrent publisher either sees
    // the dirty bits or publishes early enough for the listener to see it.
    mark_modified(addr, size);
    tell_listener(addr, size);
}

void GuestImageRegistry::mark_modified(GuestAddr addr, usize size) noexcept {
    if (m_count.load(std::memory_order_acquire) == 0) return;
    const bool everything = addr == 0 && size == 0;
    if (!everything) {
        if (size == 0) return;
        const GuestAddr end = addr + size;
        if (end <= m_lo.load(std::memory_order_relaxed) ||
            addr >= m_hi.load(std::memory_order_relaxed)) {
            return;
        }
    }
    const bool one_page = MarkMemo::single_page(addr, size);
    if (one_page && MarkMemo::done(m_layout.load(std::memory_order_acquire), addr)) return;
    std::shared_lock lock(m_mutex);
    bool settled = one_page;
    for (const auto& e : m_images) {
        settled = settled && MarkMemo::settles(addr, e->image.base, e->image.end);
        if (everything) {
            e->all_modified.store(true, std::memory_order_release);
            continue;
        }
        const GuestAddr lo = std::max(addr, e->image.base);
        const GuestAddr hi = std::min(addr + size, e->image.end);
        if (lo >= hi) continue;
        const usize first = static_cast<usize>((lo - e->image.base) >> kPageShift);
        const usize last = static_cast<usize>((hi - 1 - e->image.base) >> kPageShift);
        for (usize p = first; p <= last; ++p) {
            e->modified[p / 64].fetch_or(u64{1} << (p % 64), std::memory_order_release);
        }
    }
    if (settled) MarkMemo::remember(m_layout.load(std::memory_order_relaxed), addr);
}

void GuestImageRegistry::unregister_overlapping(GuestAddr addr, usize size) {
    if (size == 0) return;
    {
        std::unique_lock lock(m_mutex);
        const usize before = m_images.size();
        std::erase_if(m_images, [&](const std::shared_ptr<Entry>& e) {
            return e->image.base < addr + size && addr < e->image.end;
        });
        if (m_images.size() != before) refresh_bounds_locked();
    }
    tell_listener(addr, size);
}

bool GuestImageRegistry::publish_if_clean(
    const GuestImageIdentity& image, std::span<const u64> pages,
    const std::function<void()>& publish) const {
    std::unique_lock lock(m_mutex);
    const auto it = std::lower_bound(
        m_images.begin(), m_images.end(), image.base,
        [](const std::shared_ptr<Entry>& e, GuestAddr base) { return e->image.base < base; });
    if (it == m_images.end()) return false;
    const Entry& entry = **it;
    if (entry.image.base != image.base || entry.image.end != image.end ||
        entry.image.id != image.id || entry.words != pages.size() ||
        entry.all_modified.load(std::memory_order_acquire)) {
        return false;
    }
    for (usize i = 0; i < pages.size(); ++i) {
        if ((entry.modified[i].load(std::memory_order_acquire) & pages[i]) != 0) return false;
    }
    publish();
    return true;
}

const GuestImageRegistry::Entry* GuestImageRegistry::image_at_locked(
    GuestAddr addr) const noexcept {
    const auto it = std::upper_bound(
        m_images.begin(), m_images.end(), addr,
        [](GuestAddr a, const std::shared_ptr<Entry>& e) { return a < e->image.base; });
    const GuestAddr below = it == m_images.begin() ? 0 : (*(it - 1))->image.end;
    if (addr >= below) {
        // A range that starts outside every image is never wholly in one.
        t_gap = ImageGap{m_layout.load(std::memory_order_relaxed), below,
                         it == m_images.end() ? ~GuestAddr{0} : (*it)->image.base};
        return nullptr;
    }
    const Entry& e = **(it - 1);
    return addr < e.image.base ? nullptr : &e;
}

bool GuestImageRegistry::in_known_gap(GuestAddr addr) const noexcept {
    return t_gap.layout == m_layout.load(std::memory_order_acquire) &&
           addr >= t_gap.lo && addr < t_gap.hi;
}

bool GuestImageRegistry::contains(GuestAddr addr) const noexcept {
    if (m_count.load(std::memory_order_acquire) == 0 || in_known_gap(addr)) return false;
    std::shared_lock lock(m_mutex);
    return image_at_locked(addr) != nullptr;
}

GuestImageRegistry::Pages GuestImageRegistry::pages_at(GuestAddr addr, usize size,
                                                       GuestImageIdentity& out) const noexcept {
    if (m_count.load(std::memory_order_acquire) == 0 || size == 0) return Pages::None;
    // Generated code lies between images, and every translation of it asks
    // several times: answer from the gap found last while the layout stands.
    if (in_known_gap(addr)) return Pages::None;
    std::shared_lock lock(m_mutex);
    const Entry* const found = image_at_locked(addr);
    if (found == nullptr) return Pages::None;
    const Entry& e = *found;
    if (addr + size > e.image.end || addr + size < addr) return Pages::None;
    out = e.image;
    if (e.all_modified.load(std::memory_order_acquire)) return Pages::Modified;
    const usize first = static_cast<usize>((addr - e.image.base) >> kPageShift);
    const usize last = static_cast<usize>((addr + size - 1 - e.image.base) >> kPageShift);
    for (usize p = first; p <= last; ++p) {
        if ((e.modified[p / 64].load(std::memory_order_acquire) >> (p % 64)) & 1u) {
            return p == first ? Pages::Modified : Pages::Mixed;
        }
    }
    return Pages::Clean;
}

bool GuestImageRegistry::lookup_clean(GuestAddr addr, usize size,
                                      GuestImageIdentity& out) const noexcept {
    GuestImageIdentity image;
    if (pages_at(addr, size, image) != Pages::Clean) return false;
    out = image;
    return true;
}

}  // namespace vitreo
