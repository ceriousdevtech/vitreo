// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_image_journal.hpp
/// @brief Finished blocks of a translation image whose build has not ended.
///
/// Compiling a large image takes seconds, and a process may exit, or be
/// killed, at any point of it. The builder appends each batch of compiled
/// blocks here, so that the next build of the same image compiles only the
/// rest. The file belongs to the holder of the store's image build lock and is
/// removed once the image is written.
///
/// Layout: [TableHeader identity, MAC] then frames, each
///   [FrameHeader][blocks: addr, guest size, emission size, guest bytes,
///    encoded emission]...[MAC]
/// A frame's MAC (SipHash-2-4 under the store's key) covers its position too.
/// A frame cut short by a kill ends the file; one that fails its MAC is
/// skipped.

#pragma once

#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/translation_image.hpp"

#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace vitreo::cpu::jit::timage {

class ImageJournal {
public:
    using Block = JitCompiler::ImageBlockInput;

    /// Open or create the journal at @p path for images of @p identity. One
    /// left by another identity or key is started over. On a nearly full
    /// volume it is read but not extended. nullptr when the file cannot be
    /// used: build without one.
    [[nodiscard]] static std::unique_ptr<ImageJournal> open(const std::string& path,
                                                            const u8 mac_key[16],
                                                            TableHeader identity);
    ~ImageJournal();
    ImageJournal(const ImageJournal&) = delete;
    ImageJournal& operator=(const ImageJournal&) = delete;

    /// Frames an earlier build left.
    [[nodiscard]] usize frames() const noexcept { return m_frames.size(); }
    /// The blocks of frame @p index; empty when it is not authentic or not
    /// well formed. Thread-safe.
    [[nodiscard]] std::vector<Block> read(usize index) const;
    /// Append the blocks of @p batch that hold code (guest_bytes not empty)
    /// as one frame. After a failed write nothing more is kept. Thread-safe.
    void append(std::span<const Block> batch);
    /// Remove the file: the image is written.
    void discard() noexcept;

private:
    ImageJournal() = default;
    struct Frame {
        u64 at{0};
        u64 size{0};
    };
    std::string m_path;
    u8 m_key[16]{};
    int m_fd{-1};
    const u8* m_map{nullptr};
    usize m_map_size{0};
    std::vector<Frame> m_frames;
    std::mutex m_mutex;  ///< m_end, m_failed and writes
    u64 m_end{0};
    bool m_failed{false};
};

}  // namespace vitreo::cpu::jit::timage
