// SPDX-License-Identifier: LGPL-2.1-only
/// @file lzma.cpp
/// @brief Streaming LZMA decoder (see the header; every step below follows
///        the reference decoder of lzma-specification.txt).

#include "core/compression/lzma.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace vitreo::compression {

namespace {

constexpr u32 kTopValue = 1u << 24;
constexpr unsigned kNumBitModelTotalBits = 11;
constexpr unsigned kBitModelTotal = 1u << kNumBitModelTotalBits;
constexpr unsigned kNumMoveBits = 5;
constexpr u16 kProbInit = kBitModelTotal / 2;
constexpr u32 kDictMin = 1u << 12;   // LZMA_DIC_MIN

constexpr unsigned kNumStates = 12;
constexpr unsigned kNumPosBitsMax = 4;
constexpr unsigned kNumLenToPosStates = 4;
constexpr unsigned kEndPosModelIndex = 14;
constexpr unsigned kNumFullDistances = 1u << (kEndPosModelIndex >> 1);
constexpr unsigned kNumAlignBits = 4;
constexpr unsigned kMatchMinLen = 2;

// CLenDecoder: Choice, Choice2, LowCoder[16] (3-bit trees), MidCoder[16], HighCoder (8-bit).
constexpr unsigned kLenChoice = 0;
constexpr unsigned kLenChoice2 = 1;
constexpr unsigned kLenLow = 2;
constexpr unsigned kLenMid = kLenLow + (1u << kNumPosBitsMax) * (1u << 3);
constexpr unsigned kLenHigh = kLenMid + (1u << kNumPosBitsMax) * (1u << 3);
constexpr unsigned kLenSize = kLenHigh + (1u << 8);

// Offsets of the models in probs_.
constexpr unsigned kIsMatch = 0;
constexpr unsigned kIsRep = kIsMatch + (kNumStates << kNumPosBitsMax);
constexpr unsigned kIsRepG0 = kIsRep + kNumStates;
constexpr unsigned kIsRepG1 = kIsRepG0 + kNumStates;
constexpr unsigned kIsRepG2 = kIsRepG1 + kNumStates;
constexpr unsigned kIsRep0Long = kIsRepG2 + kNumStates;
constexpr unsigned kPosSlot = kIsRep0Long + (kNumStates << kNumPosBitsMax);
constexpr unsigned kPosDecoders = kPosSlot + kNumLenToPosStates * (1u << 6);
constexpr unsigned kAlign = kPosDecoders + 1 + kNumFullDistances - kEndPosModelIndex;
constexpr unsigned kLenDecoder = kAlign + (1u << kNumAlignBits);
constexpr unsigned kRepLenDecoder = kLenDecoder + kLenSize;
constexpr unsigned kProbsTotal = kRepLenDecoder + kLenSize;

}  // namespace

usize SpanSource::read(u8* out, usize size) {
    const usize n = std::min(size, bytes_.size() - pos_);
    if (n != 0) std::memcpy(out, bytes_.data() + pos_, n);
    pos_ += n;
    return n;
}

std::unique_ptr<LzmaDecoder> LzmaDecoder::create(std::span<const u8> properties,
                                                 ByteSource& input, u64 unpacked_size) {
    if (properties.size() < 5) return nullptr;
    unsigned d = properties[0];
    if (d >= 9 * 5 * 5) return nullptr;
    const unsigned lc = d % 9;
    d /= 9;
    const unsigned pb = d / 5;
    const unsigned lp = d % 5;
    u32 dict = 0;
    for (int i = 0; i < 4; ++i) dict |= static_cast<u32>(properties[1 + i]) << (8 * i);
    dict = std::max(dict, kDictMin);
    std::unique_ptr<LzmaDecoder> decoder(new (std::nothrow)
                                             LzmaDecoder(input, lc, lp, pb, dict, unpacked_size));
    if (!decoder || !decoder->window_) return nullptr;
    return decoder;
}

LzmaDecoder::LzmaDecoder(ByteSource& input, unsigned lc, unsigned lp, unsigned pb,
                         u32 dict_size, u64 unpacked_size)
    : input_(input), lc_(lc), lp_(lp), pb_(pb), dict_size_(dict_size),
      remaining_(unpacked_size) {
    u64 window = dict_size;
    if (unpacked_size != kUnknownSize) window = std::min<u64>(window, std::max<u64>(unpacked_size, 1));
    window_size_ = static_cast<usize>(window);
    window_.reset(new (std::nothrow) u8[window_size_]);
    literal_probs_.assign(static_cast<usize>(0x300) << (lc + lp), kProbInit);
    probs_.assign(kProbsTotal, kProbInit);
}

LzmaDecoder::~LzmaDecoder() = default;

u8 LzmaDecoder::next_input_byte() {
    if (in_pos_ == in_len_) {
        in_len_ = input_exhausted_ ? 0 : input_.read(in_buf_, sizeof(in_buf_));
        in_pos_ = 0;
        if (in_len_ == 0) {
            // The compressed stream ended inside the data: corrupt or truncated.
            input_exhausted_ = true;
            error_ = true;
            return 0;
        }
    }
    return in_buf_[in_pos_++];
}

bool LzmaDecoder::init_range_coder() {
    const u8 first = next_input_byte();
    for (int i = 0; i < 4; ++i) code_ = (code_ << 8) | next_input_byte();
    // The encoder always writes a zero first byte (specification: "If initial
    // byte is not equal to ZERO, the LZMA Decoder must stop decoding").
    return !error_ && first == 0 && code_ != range_;
}

inline unsigned LzmaDecoder::decode_bit(u16& prob) {
    unsigned v = prob;
    const u32 bound = (range_ >> kNumBitModelTotalBits) * v;
    unsigned symbol;
    if (code_ < bound) {
        v += (kBitModelTotal - v) >> kNumMoveBits;
        range_ = bound;
        symbol = 0;
    } else {
        v -= v >> kNumMoveBits;
        code_ -= bound;
        range_ -= bound;
        symbol = 1;
    }
    prob = static_cast<u16>(v);
    if (range_ < kTopValue) {
        range_ <<= 8;
        code_ = (code_ << 8) | next_input_byte();
    }
    return symbol;
}

u32 LzmaDecoder::decode_direct_bits(unsigned count) {
    u32 res = 0;
    do {
        range_ >>= 1;
        code_ -= range_;
        const u32 t = 0u - (code_ >> 31);
        code_ += range_ & t;
        if (range_ < kTopValue) {
            range_ <<= 8;
            code_ = (code_ << 8) | next_input_byte();
        }
        res <<= 1;
        res += t + 1;
    } while (--count);
    return res;
}

unsigned LzmaDecoder::bit_tree(u16* probs, unsigned bits) {
    unsigned m = 1;
    for (unsigned i = 0; i < bits; ++i) m = (m << 1) + decode_bit(probs[m]);
    return m - (1u << bits);
}

unsigned LzmaDecoder::bit_tree_reverse(u16* probs, unsigned bits) {
    unsigned m = 1;
    unsigned symbol = 0;
    for (unsigned i = 0; i < bits; ++i) {
        const unsigned bit = decode_bit(probs[m]);
        m = (m << 1) + bit;
        symbol |= bit << i;
    }
    return symbol;
}

unsigned LzmaDecoder::decode_length(u16* coder, unsigned pos_state) {
    if (decode_bit(coder[kLenChoice]) == 0) return bit_tree(coder + kLenLow + pos_state * 8, 3);
    if (decode_bit(coder[kLenChoice2]) == 0)
        return 8 + bit_tree(coder + kLenMid + pos_state * 8, 3);
    return 16 + bit_tree(coder + kLenHigh, 8);
}

u32 LzmaDecoder::decode_distance(unsigned len) {
    const unsigned len_state = std::min(len, kNumLenToPosStates - 1);
    const unsigned pos_slot = bit_tree(probs_.data() + kPosSlot + len_state * (1u << 6), 6);
    if (pos_slot < 4) return pos_slot;
    const unsigned direct_bits = (pos_slot >> 1) - 1;
    u32 dist = (2u | (pos_slot & 1u)) << direct_bits;
    if (pos_slot < kEndPosModelIndex) {
        dist += bit_tree_reverse(probs_.data() + kPosDecoders + dist - pos_slot, direct_bits);
    } else {
        dist += decode_direct_bits(direct_bits - kNumAlignBits) << kNumAlignBits;
        dist += bit_tree_reverse(probs_.data() + kAlign, kNumAlignBits);
    }
    return dist;
}

inline void LzmaDecoder::put(u8 byte) noexcept {
    window_[window_pos_++] = byte;
    ++total_;
}

inline u8 LzmaDecoder::byte_at_distance(u32 distance) const noexcept {
    return window_[window_pos_ >= distance ? window_pos_ - distance
                                           : window_pos_ + window_size_ - distance];
}

usize LzmaDecoder::decode_into_window(usize limit) {
    usize produced = 0;
    const u64 pos_mask = (u64{1} << pb_) - 1;
    const u64 lit_pos_mask = (u64{1} << lp_) - 1;
    while (produced < limit && !error_) {
        if (pending_match_ != 0) {
            const usize n = std::min(pending_match_, limit - produced);
            const usize distance = static_cast<usize>(rep0_) + 1u;
            usize src = window_pos_ >= distance ? window_pos_ - distance
                                                : window_pos_ + window_size_ - distance;
            if (src < window_pos_ && n <= distance) {
                // Source and destination neither overlap nor wrap.
                std::memcpy(window_.get() + window_pos_, window_.get() + src, n);
                window_pos_ += n;
                total_ += n;
            } else {
                for (usize i = 0; i < n; ++i) {
                    const u8 b = window_[src];
                    if (++src == window_size_) src = 0;
                    put(b);
                }
            }
            pending_match_ -= n;
            produced += n;
            continue;
        }
        if (remaining_ == 0) {
            finished_ = true;
            break;
        }
        const unsigned pos_state = static_cast<unsigned>(total_ & pos_mask);
        const unsigned state2 = (state_ << kNumPosBitsMax) + pos_state;
        if (decode_bit(probs_[kIsMatch + state2]) == 0) {
            const unsigned prev = total_ != 0 ? byte_at_distance(1) : 0;
            const usize lit_state =
                (static_cast<usize>(total_ & lit_pos_mask) << lc_) + (prev >> (8 - lc_));
            u16* probs = literal_probs_.data() + 0x300 * lit_state;
            unsigned symbol = 1;
            if (state_ >= 7) {
                unsigned match_byte = byte_at_distance(rep0_ + 1);
                do {
                    const unsigned match_bit = (match_byte >> 7) & 1;
                    match_byte <<= 1;
                    const unsigned bit = decode_bit(probs[((1 + match_bit) << 8) + symbol]);
                    symbol = (symbol << 1) | bit;
                    if (match_bit != bit) break;
                } while (symbol < 0x100);
            }
            while (symbol < 0x100) symbol = (symbol << 1) | decode_bit(probs[symbol]);
            put(static_cast<u8>(symbol - 0x100));
            state_ = state_ < 4 ? 0 : (state_ < 10 ? state_ - 3 : state_ - 6);
            if (remaining_ != kUnknownSize) --remaining_;
            ++produced;
            continue;
        }
        unsigned len;
        if (decode_bit(probs_[kIsRep + state_]) != 0) {
            if (total_ == 0) {
                error_ = true;
                break;
            }
            if (decode_bit(probs_[kIsRepG0 + state_]) == 0) {
                if (decode_bit(probs_[kIsRep0Long + state2]) == 0) {
                    state_ = state_ < 7 ? 9 : 11;
                    put(byte_at_distance(rep0_ + 1));
                    if (remaining_ != kUnknownSize) --remaining_;
                    ++produced;
                    continue;
                }
            } else {
                u32 dist;
                if (decode_bit(probs_[kIsRepG1 + state_]) == 0) {
                    dist = rep1_;
                } else {
                    if (decode_bit(probs_[kIsRepG2 + state_]) == 0) {
                        dist = rep2_;
                    } else {
                        dist = rep3_;
                        rep3_ = rep2_;
                    }
                    rep2_ = rep1_;
                }
                rep1_ = rep0_;
                rep0_ = dist;
            }
            len = decode_length(probs_.data() + kRepLenDecoder, pos_state);
            state_ = state_ < 7 ? 8 : 11;
        } else {
            rep3_ = rep2_;
            rep2_ = rep1_;
            rep1_ = rep0_;
            len = decode_length(probs_.data() + kLenDecoder, pos_state);
            state_ = state_ < 7 ? 7 : 10;
            rep0_ = decode_distance(len);
            if (rep0_ == 0xFFFFFFFFu) {
                // End marker: valid only where the stream really ends.
                finished_ = true;
                if (code_ != 0 || (remaining_ != kUnknownSize && remaining_ != 0)) error_ = true;
                break;
            }
            if (rep0_ >= dict_size_ || rep0_ >= total_) {
                error_ = true;
                break;
            }
        }
        len += kMatchMinLen;
        if (remaining_ != kUnknownSize) {
            if (remaining_ < len) {
                error_ = true;
                break;
            }
            remaining_ -= len;
        }
        pending_match_ = len;
    }
    return produced;
}

usize LzmaDecoder::read(u8* out, usize size) {
    if (!started_) {
        started_ = true;
        if (!init_range_coder()) error_ = true;
    }
    usize done = 0;
    while (done < size) {
        if (unread_ == 0) {
            if (error_ || (finished_ && pending_match_ == 0)) break;
            if (window_pos_ == window_size_) window_pos_ = 0;
            const usize limit = std::min(size - done, window_size_ - window_pos_);
            unread_ = decode_into_window(limit);
            if (unread_ == 0) break;
        }
        std::memcpy(out + done, window_.get() + window_pos_ - unread_, unread_);
        done += unread_;
        unread_ = 0;
    }
    return done;
}

Result<std::vector<u8>, Error> lzma_decode(std::span<const u8> properties,
                                           std::span<const u8> packed, u64 unpacked_size) {
    using R = Result<std::vector<u8>, Error>;
    SpanSource source(packed);
    auto decoder = LzmaDecoder::create(properties, source, unpacked_size);
    if (!decoder) return R::err(Error::InvalidFormat);
    if (unpacked_size > (u64{1} << 32)) return R::err(Error::NotSupported);
    std::vector<u8> out(static_cast<usize>(unpacked_size));
    const usize got = decoder->read(out.data(), out.size());
    if (got != out.size() || decoder->failed()) return R::err(Error::InvalidFormat);
    return R::ok(std::move(out));
}

}  // namespace vitreo::compression
