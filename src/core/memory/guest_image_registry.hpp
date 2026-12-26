// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file guest_image_registry.hpp
/// @brief Which guest address ranges hold a loaded PE image whose code pages
///        are unchanged since the loader finished with them.
///
/// The persistent JIT translation store (core/cpu/jit/translation_store.hpp)
/// only stores and adopts translations of image code, keyed by the image's
/// identity. This registry is its view of "image code": a range is
/// registered when a loader has relocated and bound an image, and a page
/// becomes "modified" on the first executable write or protection change
/// after that, or when the range is unmapped. Modified is sticky for the life
/// of the mapping. A clean page holds what the file and the loader put there;
/// a modified one holds code the program unpacked or patched itself, which
/// the store keeps apart (StoredKey::Unpacked).
///
/// Every loaded image is registered, whether or not the store is on: the
/// decoder and the JIT's tier policy also ask it which code is a program's own
/// and which was generated at run time, and that answer must not depend on
/// VITREO_TRANSLATION_STORE.
#pragma once

#include "core/sync/striped_rwlock.hpp"
#include <vitreo/types.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <span>
#include <vector>

namespace vitreo {

struct GuestImageIdentity {
    GuestAddr base{0};
    GuestAddr end{0};
    /// Hash of the image file's headers, size and preferred base: names one
    /// version of one module. A namespace for statistics and eviction; the
    /// store's correctness rests on its per-block byte comparison.
    u64 id{0};
    GuestAddr preferred_base{0};
};

class GuestImageRegistry {
public:
    /// Identity of an image file: headers (the first @p size_of_headers
    /// bytes), file length and preferred base.
    [[nodiscard]] static u64 identity_from_file(std::span<const u8> file,
                                                u32 size_of_headers,
                                                GuestAddr preferred_base) noexcept;

    /// Register [base, end) as a loaded, unmodified image. A previous entry
    /// overlapping the range is replaced.
    void register_image(const GuestImageIdentity& image);

    /// Mark the pages of [addr, addr + size) modified in every image they
    /// overlap. (0, 0) marks every registered image modified (the lost
    /// executable-write history sentinel).
    void note_modified(GuestAddr addr, usize size) noexcept;

    /// Forget every image overlapping [addr, addr + size).
    void unregister_overlapping(GuestAddr addr, usize size);

    /// Process-wide listener told about every range note_modified or
    /// unregister_overlapping is given ((0, u64 max) for "everything"), before
    /// either returns. Set once by the JIT's shared translation images. Both
    /// run in normal thread context (executable-write notification, release,
    /// unmap), so the listener may take locks.
    using ModifiedListener = void (*)(u64 lo, u64 hi) noexcept;
    static void set_modified_listener(ModifiedListener listener) noexcept;

    /// The image wholly containing [addr, addr + size) when none of the
    /// range's pages is modified.
    [[nodiscard]] bool lookup_clean(GuestAddr addr, usize size,
                                    GuestImageIdentity& out) const noexcept;

    /// What the pages of a range hold.
    enum class Pages : u8 {
        None,      ///< not wholly in one image
        Clean,     ///< no page modified: lookup_clean
        Modified,  ///< the first page is modified
        Mixed,     ///< the first page is clean, a later one is not
    };
    /// The state of [addr, addr + size), and the image it lies in unless None.
    /// Mixed is a state of its own because the decoder goes by the page a
    /// block starts on.
    [[nodiscard]] Pages pages_at(GuestAddr addr, usize size,
                                 GuestImageIdentity& out) const noexcept;

    /// Whether @p addr lies in a loaded image, its page modified or not: the
    /// code of a program, if unpacked or patched, rather than code generated
    /// at run time.
    [[nodiscard]] bool contains(GuestAddr addr) const noexcept;

    /// Run publish while the exact image is registered and every page selected
    /// by the bitmap (relative to image.base) is clean. The callback must not
    /// call back into the registry.
    bool publish_if_clean(const GuestImageIdentity& image, std::span<const u64> pages,
                          const std::function<void()>& publish) const;

    [[nodiscard]] bool empty() const noexcept {
        return m_count.load(std::memory_order_acquire) == 0;
    }

    static constexpr u32 kPageShift = 12;

private:
    struct Entry {
        GuestImageIdentity image;
        std::unique_ptr<std::atomic<u64>[]> modified;  ///< one bit per page
        usize words{0};
        std::atomic<bool> all_modified{false};
    };
    /// Shared for every lookup of every thread that meets new code; exclusive
    /// when an image is mapped or unmapped.
    mutable StripedRwLock m_mutex;
    std::vector<std::shared_ptr<Entry>> m_images;  ///< sorted by base
    std::atomic<usize> m_count{0};
    std::atomic<GuestAddr> m_lo{~GuestAddr{0}};
    std::atomic<GuestAddr> m_hi{0};
    /// Names the current set of images: a process-unique value replaced
    /// whenever the set changes, so a thread can keep the image-free range it
    /// last found (lookup_clean) without the lock.
    std::atomic<u64> m_layout{0};
    void mark_modified(GuestAddr addr, usize size) noexcept;
    /// The image @p addr lies in, or null. Under the lock.
    [[nodiscard]] const Entry* image_at_locked(GuestAddr addr) const noexcept;
    /// This thread already found @p addr to lie between images.
    [[nodiscard]] bool in_known_gap(GuestAddr addr) const noexcept;
    void refresh_bounds_locked() noexcept;
};

}  // namespace vitreo
