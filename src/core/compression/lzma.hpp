// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file lzma.hpp
/// @brief A streaming LZMA decoder (the "LZMA specification" of the LZMA SDK,
///        lzma-specification.txt: range decoder, literal/match/rep decoding,
///        the 5-byte properties lc/lp/pb + dictionary size).
///
/// The decoder pulls compressed bytes from a ByteSource and hands out
/// decompressed bytes on demand, keeping only the sliding window
/// (min(dictionary size, unpacked size) bytes) in memory, so a multi-GiB
/// solid 7z folder can be decoded to reach one member near its end.
/// Streams with a known unpacked size are decoded to exactly that size (an
/// end marker is accepted when it comes there); a stream of unknown size
/// must end with the marker.

#include <vitreo/common.hpp>

#include <memory>
#include <span>
#include <vector>

namespace vitreo::compression {

/// A pull-style byte stream. read() returns how many bytes it stored (fewer
/// than asked only at the end of the stream or on an error); failed() tells
/// the two apart.
class ByteSource {
public:
    virtual ~ByteSource() = default;
    [[nodiscard]] virtual usize read(u8* out, usize size) = 0;
    [[nodiscard]] virtual bool failed() const noexcept { return false; }
};

/// A ByteSource over bytes the caller keeps alive.
class SpanSource final : public ByteSource {
public:
    explicit SpanSource(std::span<const u8> bytes) noexcept : bytes_(bytes) {}
    usize read(u8* out, usize size) override;

private:
    std::span<const u8> bytes_;
    usize pos_ = 0;
};

class LzmaDecoder final : public ByteSource {
public:
    static constexpr u64 kUnknownSize = ~u64{0};

    /// @p properties: the 5 property bytes (lc/lp/pb byte, then the
    /// little-endian dictionary size). @p unpacked_size may be kUnknownSize.
    /// Fails (nullptr) for invalid properties or when the window cannot be
    /// allocated.
    [[nodiscard]] static std::unique_ptr<LzmaDecoder> create(std::span<const u8> properties,
                                                             ByteSource& input,
                                                             u64 unpacked_size);
    ~LzmaDecoder() override;

    usize read(u8* out, usize size) override;
    [[nodiscard]] bool failed() const noexcept override { return error_; }

private:
    LzmaDecoder(ByteSource& input, unsigned lc, unsigned lp, unsigned pb, u32 dict_size,
                u64 unpacked_size);

    u8 next_input_byte();
    bool init_range_coder();
    unsigned decode_bit(u16& prob);
    u32 decode_direct_bits(unsigned count);
    unsigned bit_tree(u16* probs, unsigned bits);
    unsigned bit_tree_reverse(u16* probs, unsigned bits);
    unsigned decode_length(u16* coder, unsigned pos_state);
    u32 decode_distance(unsigned len);
    /// Decode into the window until @p limit new bytes are there or the
    /// stream ends; returns how many were produced.
    usize decode_into_window(usize limit);
    void put(u8 byte) noexcept;
    [[nodiscard]] u8 byte_at_distance(u32 distance) const noexcept;  // 1 = previous byte

    ByteSource& input_;
    u8 in_buf_[1 << 16];
    usize in_pos_ = 0;
    usize in_len_ = 0;
    bool input_exhausted_ = false;

    unsigned lc_, lp_, pb_;
    u32 dict_size_;          // as declared (distances are checked against it)
    usize window_size_;      // allocated: min(dict_size_, unpacked size), >= 1
    std::unique_ptr<u8[]> window_;
    usize window_pos_ = 0;   // next write position
    u64 total_ = 0;          // bytes decoded so far
    u64 remaining_;          // kUnknownSize when not known
    usize unread_ = 0;       // decoded bytes before window_pos_ not yet handed out

    u32 range_ = 0xFFFFFFFFu;
    u32 code_ = 0;
    bool started_ = false;
    bool finished_ = false;
    bool error_ = false;

    unsigned state_ = 0;
    u32 rep0_ = 0, rep1_ = 0, rep2_ = 0, rep3_ = 0;
    usize pending_match_ = 0;  // bytes of the current match still to copy

    std::vector<u16> literal_probs_;
    std::vector<u16> probs_;     // every other model, laid out by offsets in lzma.cpp
};

/// Decode a whole LZMA stream of known size into memory.
[[nodiscard]] Result<std::vector<u8>, Error> lzma_decode(std::span<const u8> properties,
                                                         std::span<const u8> packed,
                                                         u64 unpacked_size);

}  // namespace vitreo::compression
