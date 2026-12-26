// SPDX-License-Identifier: LGPL-2.1-only
/// @file seven_zip.cpp
/// @brief 7z archive reader (see the header; structure names follow
///        DOC/7zFormat.txt, method IDs DOC/Methods.txt).

#include "core/compression/seven_zip.hpp"

#include "core/compression/lzma.hpp"
#include "core/compression/zip.hpp"   // crc32: 7z uses the same CRC-32

#include <algorithm>
#include <cstring>
#include <memory>

namespace vitreo::compression::seven_zip {

namespace {

constexpr u8 kSignature[6] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};
constexpr usize kSignatureHeaderSize = 32;

// Property IDs (7zFormat.txt "Property IDs").
enum : u8 {
    kEnd = 0x00,
    kHeader = 0x01,
    kArchiveProperties = 0x02,
    kAdditionalStreamsInfo = 0x03,
    kMainStreamsInfo = 0x04,
    kFilesInfo = 0x05,
    kPackInfo = 0x06,
    kUnPackInfo = 0x07,
    kSubStreamsInfo = 0x08,
    kSize = 0x09,
    kCRC = 0x0A,
    kFolder = 0x0B,
    kCodersUnPackSize = 0x0C,
    kNumUnPackStream = 0x0D,
    kEmptyStream = 0x0E,
    kEmptyFile = 0x0F,
    kName = 0x11,
    kWinAttributes = 0x15,
    kEncodedHeader = 0x17,
};

constexpr u32 kFileAttributeDirectory = 0x10;

const std::vector<u8> kMethodCopy = {0x00};
const std::vector<u8> kMethodLzma = {0x03, 0x01, 0x01};
const std::vector<u8> kMethodBcj2 = {0x03, 0x03, 0x01, 0x1B};

u32 le32(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) |
           (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24);
}
u64 le64(const u8* p) { return static_cast<u64>(le32(p)) | (static_cast<u64>(le32(p + 4)) << 32); }

/// Cursor over header bytes. Any read past the end sets `bad` and yields 0.
struct Reader {
    std::span<const u8> bytes;
    usize pos = 0;
    bool bad = false;

    bool has(usize n) {
        if (bytes.size() - pos < n) {
            bad = true;
            return false;
        }
        return true;
    }
    u8 byte() { return has(1) ? bytes[pos++] : 0; }
    u32 u32le() {
        if (!has(4)) return 0;
        const u32 v = le32(bytes.data() + pos);
        pos += 4;
        return v;
    }
    /// 7zFormat.txt "UINT64": the count of leading one bits of the first
    /// byte is the number of extra little-endian bytes.
    u64 number() {
        const u8 first = byte();
        u8 mask = 0x80;
        u64 value = 0;
        for (int i = 0; i < 8; ++i) {
            if ((first & mask) == 0) {
                const u64 high = first & (mask - 1u);
                value |= high << (8 * i);
                return value;
            }
            value |= static_cast<u64>(byte()) << (8 * i);
            mask >>= 1;
        }
        return value;
    }
    std::span<const u8> take(u64 n) {
        if (n > bytes.size() - pos) {
            bad = true;
            return {};
        }
        auto s = bytes.subspan(pos, static_cast<usize>(n));
        pos += static_cast<usize>(n);
        return s;
    }
    /// A count that has to fit in what is left (each item takes >= 1 bit).
    bool plausible_count(u64 n) const { return n <= (bytes.size() - pos) * 8 + 1; }
};

std::vector<bool> read_bits(Reader& r, u64 count) {
    std::vector<bool> bits(static_cast<usize>(count));
    u8 current = 0;
    u8 mask = 0;
    for (usize i = 0; i < bits.size(); ++i) {
        if (mask == 0) {
            current = r.byte();
            mask = 0x80;
        }
        bits[i] = (current & mask) != 0;
        mask >>= 1;
    }
    return bits;
}

/// 7zFormat.txt "Digests".
std::vector<std::optional<u32>> read_digests(Reader& r, u64 count) {
    const u8 all_defined = r.byte();
    std::vector<bool> defined = all_defined != 0 ? std::vector<bool>(static_cast<usize>(count), true)
                                                 : read_bits(r, count);
    std::vector<std::optional<u32>> out(static_cast<usize>(count));
    for (usize i = 0; i < out.size(); ++i) {
        if (defined[i]) out[i] = r.u32le();
    }
    return out;
}

std::string utf16le_to_utf8(std::span<const u8> units) {
    std::string out;
    for (usize i = 0; i + 1 < units.size(); i += 2) {
        u32 c = units[i] | (static_cast<u32>(units[i + 1]) << 8);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < units.size()) {
            const u32 low = units[i + 2] | (static_cast<u32>(units[i + 3]) << 8);
            if (low >= 0xDC00 && low < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

/// Buffered byte-at-a-time access to a ByteSource.
class BufferedInput {
public:
    explicit BufferedInput(ByteSource& source) : source_(source) {}
    /// The next byte, or -1 at the end of the stream.
    int next() {
        if (pos_ == len_) {
            if (eof_) return -1;
            len_ = source_.read(buf_.get(), kSize);
            pos_ = 0;
            if (len_ == 0) {
                eof_ = true;
                return -1;
            }
        }
        return buf_[pos_++];
    }
    [[nodiscard]] bool failed() const { return source_.failed(); }
    /// The buffered bytes not yet taken (refilled when empty; empty at the end).
    std::span<const u8> available() {
        if (pos_ == len_ && !eof_) {
            len_ = source_.read(buf_.get(), kSize);
            pos_ = 0;
            if (len_ == 0) eof_ = true;
        }
        return {buf_.get() + pos_, len_ - pos_};
    }
    void consume(usize n) { pos_ += n; }

private:
    static constexpr usize kSize = 1 << 16;
    ByteSource& source_;
    std::unique_ptr<u8[]> buf_{new u8[kSize]};
    usize pos_ = 0;
    usize len_ = 0;
    bool eof_ = false;
};

/// The x86 branch converter with four streams (method 03 03 01 1B): the
/// main stream, CALL (E8) targets, JMP/Jcc (E9, 0F 8x) targets, both
/// big-endian absolute, and a range-coded stream of one adaptive bit per
/// candidate opcode saying whether it was converted (bit models as in LZMA:
/// 11-bit probabilities, move bits 5; context = the previous byte for E8,
/// one model for E9, one for Jcc).
class Bcj2Decoder final : public ByteSource {
public:
    Bcj2Decoder(ByteSource& main, ByteSource& call, ByteSource& jump, ByteSource& rc,
                u64 out_size)
        : main_(main), call_(call), jump_(jump), rc_(rc), remaining_(out_size) {
        std::fill(std::begin(probs_), std::end(probs_), static_cast<u16>(1024));
    }

    usize read(u8* out, usize size) override {
        if (!started_) {
            started_ = true;
            for (int i = 0; i < 5; ++i) code_ = (code_ << 8) | rc_byte();
        }
        usize done = 0;
        while (done < size && remaining_ != 0 && !error_) {
            if (pending_len_ != 0) {
                out[done++] = pending_[4 - pending_len_];
                --pending_len_;
                --remaining_;
                continue;
            }
            // Copy the run of bytes up to the next CALL/JMP/Jcc candidate.
            const std::span<const u8> avail = main_.available();
            if (avail.empty()) {
                error_ = true;   // the main stream is shorter than the output
                break;
            }
            const usize span = static_cast<usize>(
                std::min<u64>({avail.size(), size - done, remaining_}));
            usize run = 0;
            u8 prev = prev_;
            while (run < span) {
                const u8 c = avail[run];
                if ((c & 0xFE) == 0xE8 || (prev == 0x0F && (c & 0xF0) == 0x80)) break;
                prev = c;
                ++run;
            }
            if (run != 0) {
                std::memcpy(out + done, avail.data(), run);
                main_.consume(run);
                done += run;
                remaining_ -= run;
                out_pos_ += static_cast<u32>(run);
                prev_ = prev;
                continue;
            }
            const u8 b = avail[0];
            main_.consume(1);
            out[done++] = b;
            --remaining_;
            ++out_pos_;
            const bool is_jump = (b & 0xFE) == 0xE8 || (prev_ == 0x0F && (b & 0xF0) == 0x80);
            if (!is_jump || remaining_ == 0) {
                prev_ = b;
                continue;
            }
            u16& prob = b == 0xE8 ? probs_[prev_] : (b == 0xE9 ? probs_[256] : probs_[257]);
            if (decode_bit(prob) == 0) {
                prev_ = b;
                continue;
            }
            BufferedInput& targets = b == 0xE8 ? call_ : jump_;
            u32 src = 0;
            for (int i = 0; i < 4; ++i) {
                const int t = targets.next();
                if (t < 0) {
                    error_ = true;
                    break;
                }
                src = (src << 8) | static_cast<u32>(t);
            }
            if (error_) break;
            const u32 dest = src - (out_pos_ + 4);
            pending_[0] = static_cast<u8>(dest);
            pending_[1] = static_cast<u8>(dest >> 8);
            pending_[2] = static_cast<u8>(dest >> 16);
            pending_[3] = static_cast<u8>(dest >> 24);
            pending_len_ = 4;
            out_pos_ += 4;
            prev_ = pending_[3];
        }
        return done;
    }
    [[nodiscard]] bool failed() const noexcept override { return error_; }

private:
    u8 rc_byte() {
        const int b = rc_.next();
        return b < 0 ? 0 : static_cast<u8>(b);
    }
    unsigned decode_bit(u16& prob) {
        if (range_ < (1u << 24)) {
            range_ <<= 8;
            code_ = (code_ << 8) | rc_byte();
        }
        const u32 bound = (range_ >> 11) * prob;
        if (code_ < bound) {
            range_ = bound;
            prob = static_cast<u16>(prob + ((2048 - prob) >> 5));
            return 0;
        }
        range_ -= bound;
        code_ -= bound;
        prob = static_cast<u16>(prob - (prob >> 5));
        return 1;
    }

    BufferedInput main_, call_, jump_, rc_;
    u64 remaining_;
    u16 probs_[258];
    u32 range_ = 0xFFFFFFFFu;
    u32 code_ = 0;
    u32 out_pos_ = 0;
    u8 prev_ = 0;
    u8 pending_[4] = {};
    unsigned pending_len_ = 0;
    bool started_ = false;
    bool error_ = false;
};

struct StreamsInfo {
    std::vector<u64> pack_offsets;   // absolute in the archive span
    std::vector<u64> pack_sizes;
    std::vector<Archive::Folder> folders;
    // Substreams, folder by folder.
    std::vector<u64> substream_counts;
    std::vector<u64> substream_sizes;
    std::vector<std::optional<u32>> substream_crcs;
};

u32 main_out_index(const Archive::Folder& folder) {
    u32 total_out = 0;
    for (const auto& c : folder.coders) total_out += c.num_out;
    for (u32 i = 0; i < total_out; ++i) {
        const bool bound = std::any_of(folder.bind_pairs.begin(), folder.bind_pairs.end(),
                                       [&](const auto& p) { return p.second == i; });
        if (!bound) return i;
    }
    return 0;
}

u64 folder_unpack_size(const Archive::Folder& folder) {
    const u32 out = main_out_index(folder);
    return out < folder.unpack_sizes.size() ? folder.unpack_sizes[out] : 0;
}

Error read_folder(Reader& r, Archive::Folder& folder) {
    const u64 num_coders = r.number();
    if (num_coders == 0 || num_coders > 64) return Error::InvalidFormat;
    u64 total_in = 0, total_out = 0;
    for (u64 i = 0; i < num_coders; ++i) {
        const u8 flags = r.byte();
        if (flags & 0x80) return Error::NotSupported;   // alternative methods
        Archive::Coder coder;
        const auto id = r.take(flags & 0x0F);
        coder.method.assign(id.begin(), id.end());
        if (flags & 0x10) {
            const u64 in = r.number();
            const u64 out = r.number();
            if (in == 0 || in > 64 || out == 0 || out > 64) return Error::InvalidFormat;
            coder.num_in = static_cast<u32>(in);
            coder.num_out = static_cast<u32>(out);
        }
        if (flags & 0x20) {
            const auto props = r.take(r.number());
            coder.properties.assign(props.begin(), props.end());
        }
        total_in += coder.num_in;
        total_out += coder.num_out;
        folder.coders.push_back(std::move(coder));
    }
    if (total_out == 0 || total_in < total_out - 1) return Error::InvalidFormat;
    for (u64 i = 0; i + 1 < total_out; ++i) {
        const u64 in = r.number();
        const u64 out = r.number();
        if (in >= total_in || out >= total_out) return Error::InvalidFormat;
        folder.bind_pairs.emplace_back(static_cast<u32>(in), static_cast<u32>(out));
    }
    const u64 num_packed = total_in - (total_out - 1);
    if (num_packed == 1) {
        for (u32 i = 0; i < total_in; ++i) {
            const bool bound = std::any_of(folder.bind_pairs.begin(), folder.bind_pairs.end(),
                                           [&](const auto& p) { return p.first == i; });
            if (!bound) {
                folder.packed_in.push_back(i);
                break;
            }
        }
        if (folder.packed_in.empty()) return Error::InvalidFormat;
    } else {
        for (u64 i = 0; i < num_packed; ++i) {
            const u64 in = r.number();
            if (in >= total_in) return Error::InvalidFormat;
            folder.packed_in.push_back(static_cast<u32>(in));
        }
    }
    return r.bad ? Error::InvalidFormat : Error::None;
}

/// 7zFormat.txt "Streams Info" (PackInfo, CodersInfo, SubStreamsInfo).
Error read_streams_info(Reader& r, u64 archive_size, StreamsInfo& info) {
    bool have_substreams = false;
    for (;;) {
        const u8 id = r.byte();
        if (r.bad) return Error::InvalidFormat;
        if (id == kEnd) break;
        if (id == kPackInfo) {
            const u64 pack_pos = r.number();
            const u64 count = r.number();
            if (!r.plausible_count(count)) return Error::InvalidFormat;
            for (;;) {
                const u8 sub = r.byte();
                if (r.bad) return Error::InvalidFormat;
                if (sub == kEnd) break;
                if (sub == kSize) {
                    u64 offset = kSignatureHeaderSize + pack_pos;
                    for (u64 i = 0; i < count; ++i) {
                        const u64 size = r.number();
                        if (offset > archive_size || size > archive_size - offset)
                            return Error::InvalidFormat;
                        info.pack_offsets.push_back(offset);
                        info.pack_sizes.push_back(size);
                        offset += size;
                    }
                } else if (sub == kCRC) {
                    (void)read_digests(r, count);
                } else {
                    return Error::InvalidFormat;
                }
            }
            if (info.pack_sizes.size() != count) return Error::InvalidFormat;
        } else if (id == kUnPackInfo) {
            if (r.byte() != kFolder) return Error::InvalidFormat;
            const u64 count = r.number();
            if (!r.plausible_count(count)) return Error::InvalidFormat;
            if (r.byte() != 0) return Error::NotSupported;   // External
            u32 pack_index = 0;
            for (u64 i = 0; i < count; ++i) {
                Archive::Folder folder;
                if (const Error e = read_folder(r, folder); e != Error::None) return e;
                folder.first_pack_stream = pack_index;
                pack_index += static_cast<u32>(folder.packed_in.size());
                info.folders.push_back(std::move(folder));
            }
            if (r.byte() != kCodersUnPackSize) return Error::InvalidFormat;
            for (auto& folder : info.folders) {
                u32 outs = 0;
                for (const auto& c : folder.coders) outs += c.num_out;
                for (u32 o = 0; o < outs; ++o) folder.unpack_sizes.push_back(r.number());
            }
            for (;;) {
                const u8 sub = r.byte();
                if (r.bad) return Error::InvalidFormat;
                if (sub == kEnd) break;
                if (sub != kCRC) return Error::InvalidFormat;
                const auto crcs = read_digests(r, info.folders.size());
                for (usize i = 0; i < crcs.size(); ++i) info.folders[i].crc = crcs[i];
            }
        } else if (id == kSubStreamsInfo) {
            have_substreams = true;
            info.substream_counts.assign(info.folders.size(), 1);
            u8 sub = r.byte();
            if (sub == kNumUnPackStream) {
                for (auto& n : info.substream_counts) {
                    n = r.number();
                    if (!r.plausible_count(n)) return Error::InvalidFormat;
                }
                sub = r.byte();
            }
            const bool have_sizes = sub == kSize;
            for (usize f = 0; f < info.folders.size(); ++f) {
                const u64 n = info.substream_counts[f];
                if (n == 0) continue;
                const u64 total = folder_unpack_size(info.folders[f]);
                u64 sum = 0;
                if (n > 1 && !have_sizes) return Error::InvalidFormat;
                for (u64 k = 0; k + 1 < n; ++k) {
                    const u64 size = r.number();
                    if (size > total - sum) return Error::InvalidFormat;
                    info.substream_sizes.push_back(size);
                    sum += size;
                }
                info.substream_sizes.push_back(total - sum);
            }
            if (have_sizes) sub = r.byte();
            // CRCs: a folder with one substream and its own CRC needs none.
            u64 unknown = 0;
            for (usize f = 0; f < info.folders.size(); ++f) {
                const u64 n = info.substream_counts[f];
                if (!(n == 1 && info.folders[f].crc)) unknown += n;
            }
            std::vector<std::optional<u32>> digests;
            for (;;) {
                if (r.bad) return Error::InvalidFormat;
                if (sub == kEnd) break;
                if (sub == kCRC) {
                    digests = read_digests(r, unknown);
                } else {
                    return Error::InvalidFormat;
                }
                sub = r.byte();
            }
            usize next = 0;
            for (usize f = 0; f < info.folders.size(); ++f) {
                const u64 n = info.substream_counts[f];
                if (n == 1 && info.folders[f].crc) {
                    info.substream_crcs.push_back(info.folders[f].crc);
                    continue;
                }
                for (u64 k = 0; k < n; ++k) {
                    info.substream_crcs.push_back(next < digests.size() ? digests[next]
                                                                        : std::nullopt);
                    ++next;
                }
            }
        } else {
            return Error::InvalidFormat;
        }
    }
    if (!have_substreams) {
        info.substream_counts.assign(info.folders.size(), 1);
        for (const auto& folder : info.folders) {
            info.substream_sizes.push_back(folder_unpack_size(folder));
            info.substream_crcs.push_back(folder.crc);
        }
    }
    for (const auto& folder : info.folders) {
        if (folder.first_pack_stream + folder.packed_in.size() > info.pack_sizes.size())
            return Error::InvalidFormat;
    }
    return r.bad ? Error::InvalidFormat : Error::None;
}

}  // namespace

/// Builds the decoder graph of one folder: each coder's output is a
/// ByteSource over its inputs, each input either a pack stream or another
/// coder's output (a bind pair).
struct FolderDecoder {
    std::span<const u8> archive;
    const std::vector<u64>& pack_offsets;
    const std::vector<u64>& pack_sizes;
    const Archive::Folder& folder;
    std::vector<std::unique_ptr<ByteSource>> owned;
    Error error = Error::None;
    int depth = 0;

    ByteSource* in_source(u32 in_index) {
        for (const auto& [in, out] : folder.bind_pairs) {
            if (in == in_index) return out_source(out);
        }
        for (usize k = 0; k < folder.packed_in.size(); ++k) {
            if (folder.packed_in[k] != in_index) continue;
            const usize stream = folder.first_pack_stream + k;
            owned.push_back(std::make_unique<SpanSource>(
                archive.subspan(static_cast<usize>(pack_offsets[stream]),
                                static_cast<usize>(pack_sizes[stream]))));
            return owned.back().get();
        }
        error = Error::InvalidFormat;
        return nullptr;
    }

    ByteSource* out_source(u32 out_index) {
        if (++depth > 64) {
            error = Error::InvalidFormat;
            return nullptr;
        }
        u32 in_base = 0, out_base = 0;
        for (const auto& coder : folder.coders) {
            if (out_index >= out_base && out_index < out_base + coder.num_out) {
                if (coder.num_out != 1) {
                    error = Error::NotSupported;
                    return nullptr;
                }
                const u64 size = folder.unpack_sizes[out_index];
                if (coder.method == kMethodCopy && coder.num_in == 1) return in_source(in_base);
                if (coder.method == kMethodLzma && coder.num_in == 1) {
                    ByteSource* in = in_source(in_base);
                    if (in == nullptr) return nullptr;
                    auto lzma = LzmaDecoder::create(coder.properties, *in, size);
                    if (!lzma) {
                        error = Error::InvalidFormat;
                        return nullptr;
                    }
                    owned.push_back(std::move(lzma));
                    return owned.back().get();
                }
                if (coder.method == kMethodBcj2 && coder.num_in == 4) {
                    ByteSource* ins[4];
                    for (u32 i = 0; i < 4; ++i) {
                        ins[i] = in_source(in_base + i);
                        if (ins[i] == nullptr) return nullptr;
                    }
                    owned.push_back(
                        std::make_unique<Bcj2Decoder>(*ins[0], *ins[1], *ins[2], *ins[3], size));
                    return owned.back().get();
                }
                error = Error::NotSupported;
                return nullptr;
            }
            in_base += coder.num_in;
            out_base += coder.num_out;
        }
        error = Error::InvalidFormat;
        return nullptr;
    }
};

namespace {

/// Decode a whole (small) folder, as the encoded header is.
Result<std::vector<u8>, Error> decode_folder(std::span<const u8> archive, const StreamsInfo& info,
                                             usize folder_index) {
    using R = Result<std::vector<u8>, Error>;
    const Archive::Folder& folder = info.folders[folder_index];
    const u64 size = folder_unpack_size(folder);
    if (size > (u64{64} << 20)) return R::err(Error::NotSupported);
    FolderDecoder decoder{archive, info.pack_offsets, info.pack_sizes, folder, {}};
    ByteSource* out = decoder.out_source(main_out_index(folder));
    if (out == nullptr) return R::err(decoder.error);
    std::vector<u8> bytes(static_cast<usize>(size));
    if (out->read(bytes.data(), bytes.size()) != bytes.size() || out->failed())
        return R::err(Error::InvalidFormat);
    if (folder.crc && zip::crc32(bytes) != *folder.crc) return R::err(Error::InvalidFormat);
    return R::ok(std::move(bytes));
}

Error read_files_info(Reader& r, std::vector<Entry>& entries) {
    const u64 num_files = r.number();
    if (!r.plausible_count(num_files)) return Error::InvalidFormat;
    entries.assign(static_cast<usize>(num_files), Entry{});
    std::vector<bool> empty_stream(entries.size(), false);
    std::vector<bool> empty_file;
    std::vector<std::optional<u32>> attributes(entries.size());
    for (;;) {
        const u8 type = r.byte();
        if (r.bad) return Error::InvalidFormat;
        if (type == kEnd) break;
        Reader prop{r.take(r.number())};
        if (r.bad) return Error::InvalidFormat;
        switch (type) {
            case kEmptyStream:
                empty_stream = read_bits(prop, num_files);
                break;
            case kEmptyFile:
                empty_file = read_bits(
                    prop, static_cast<u64>(std::count(empty_stream.begin(), empty_stream.end(), true)));
                break;
            case kName: {
                if (prop.byte() != 0) return Error::NotSupported;   // External
                usize start = prop.pos;
                usize file = 0;
                for (usize i = prop.pos; i + 1 < prop.bytes.size() && file < entries.size(); i += 2) {
                    if (prop.bytes[i] == 0 && prop.bytes[i + 1] == 0) {
                        entries[file++].name =
                            utf16le_to_utf8(prop.bytes.subspan(start, i - start));
                        start = i + 2;
                    }
                }
                if (file != entries.size()) return Error::InvalidFormat;
                break;
            }
            case kWinAttributes: {
                const u8 all = prop.byte();
                std::vector<bool> defined = all != 0 ? std::vector<bool>(entries.size(), true)
                                                     : read_bits(prop, num_files);
                if (prop.byte() != 0) return Error::NotSupported;   // External
                for (usize i = 0; i < entries.size(); ++i) {
                    if (defined[i]) attributes[i] = prop.u32le();
                }
                break;
            }
            default:
                break;   // times, kAnti, kStartPos, kDummy: not needed to extract
        }
        if (prop.bad) return Error::InvalidFormat;
    }
    usize empty_index = 0;
    for (usize i = 0; i < entries.size(); ++i) {
        Entry& e = entries[i];
        e.has_stream = !empty_stream[i];
        if (!e.has_stream) {
            const bool is_file = empty_index < empty_file.size() && empty_file[empty_index];
            ++empty_index;
            e.is_directory = !is_file;
        }
        if (attributes[i] && (*attributes[i] & kFileAttributeDirectory)) e.is_directory = true;
    }
    return Error::None;
}

bool same_name(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        const char x = a[i] == '\\' ? '/' : a[i];
        const char y = b[i] == '\\' ? '/' : b[i];
        if (x != y) return false;
    }
    return true;
}

}  // namespace

struct ArchiveParser {
    static Result<Archive, Error> parse_at(std::span<const u8> archive) {
        using R = Result<Archive, Error>;
        const u8* h = archive.data();
        if (archive.size() < kSignatureHeaderSize || std::memcmp(h, kSignature, 6) != 0)
            return R::err(Error::InvalidFormat);
        if (h[6] != 0) return R::err(Error::NotSupported);   // major version
        if (zip::crc32(archive.subspan(12, 20)) != le32(h + 8)) return R::err(Error::InvalidFormat);
        const u64 next_offset = le64(h + 12);
        const u64 next_size = le64(h + 20);
        const u32 next_crc = le32(h + 28);
        const u64 avail = archive.size() - kSignatureHeaderSize;
        if (next_offset > avail || next_size > avail - next_offset || next_size == 0)
            return R::err(Error::InvalidFormat);
        auto header = archive.subspan(static_cast<usize>(kSignatureHeaderSize + next_offset),
                                      static_cast<usize>(next_size));
        if (zip::crc32(header) != next_crc) return R::err(Error::InvalidFormat);

        Archive out;
        out.archive_ = archive;
        std::vector<u8> decoded;
        for (int round = 0; round < 4; ++round) {
            Reader r{header};
            const u8 id = r.byte();
            if (id == kEncodedHeader) {
                StreamsInfo info;
                if (const Error e = read_streams_info(r, archive.size(), info); e != Error::None)
                    return R::err(e);
                if (info.folders.empty()) return R::err(Error::InvalidFormat);
                auto bytes = decode_folder(archive, info, 0);
                if (bytes.is_err()) return R::err(bytes.error());
                decoded = std::move(bytes).value();
                header = decoded;
                continue;
            }
            if (id != kHeader) return R::err(Error::InvalidFormat);
            StreamsInfo main;
            for (;;) {
                const u8 section = r.byte();
                if (r.bad) return R::err(Error::InvalidFormat);
                if (section == kEnd) break;
                if (section == kArchiveProperties) {
                    for (;;) {
                        const u8 type = r.byte();
                        if (r.bad) return R::err(Error::InvalidFormat);
                        if (type == 0) break;
                        (void)r.take(r.number());
                    }
                } else if (section == kAdditionalStreamsInfo) {
                    return R::err(Error::NotSupported);
                } else if (section == kMainStreamsInfo) {
                    if (const Error e = read_streams_info(r, archive.size(), main); e != Error::None)
                        return R::err(e);
                } else if (section == kFilesInfo) {
                    if (const Error e = read_files_info(r, out.entries_); e != Error::None)
                        return R::err(e);
                } else {
                    return R::err(Error::InvalidFormat);
                }
            }
            // Give each file with data the next substream, folder by folder.
            usize folder = 0, substream = 0;
            u64 in_folder = 0, offset = 0;
            for (Entry& e : out.entries_) {
                if (!e.has_stream) continue;
                while (folder < main.folders.size() && in_folder >= main.substream_counts[folder]) {
                    ++folder;
                    in_folder = 0;
                    offset = 0;
                }
                if (folder >= main.folders.size() || substream >= main.substream_sizes.size())
                    return R::err(Error::InvalidFormat);
                e.folder = static_cast<u32>(folder);
                e.offset_in_folder = offset;
                e.size = main.substream_sizes[substream];
                e.crc = substream < main.substream_crcs.size() ? main.substream_crcs[substream]
                                                               : std::nullopt;
                offset += e.size;
                ++substream;
                ++in_folder;
            }
            out.pack_offsets_ = std::move(main.pack_offsets);
            out.pack_sizes_ = std::move(main.pack_sizes);
            out.folders_ = std::move(main.folders);
            return R::ok(std::move(out));
        }
        return R::err(Error::InvalidFormat);
    }

    static Result<std::vector<u8>, Error> extract(const Archive& a, const Entry& e) {
        using R = Result<std::vector<u8>, Error>;
        if (!e.has_stream) return R::ok(std::vector<u8>{});
        if (e.folder >= a.folders_.size()) return R::err(Error::InvalidFormat);
        const Archive::Folder& folder = a.folders_[e.folder];
        FolderDecoder decoder{a.archive_, a.pack_offsets_, a.pack_sizes_, folder, {}};
        ByteSource* out = decoder.out_source(main_out_index(folder));
        if (out == nullptr) return R::err(decoder.error);
        // Decode and drop the members before this one.
        constexpr usize kChunk = 1 << 20;
        std::unique_ptr<u8[]> scratch(new u8[kChunk]);
        u64 skip = e.offset_in_folder;
        while (skip != 0) {
            const usize want = static_cast<usize>(std::min<u64>(skip, kChunk));
            const usize got = out->read(scratch.get(), want);
            if (got != want) return R::err(Error::InvalidFormat);
            skip -= got;
        }
        std::vector<u8> bytes(static_cast<usize>(e.size));
        if (out->read(bytes.data(), bytes.size()) != bytes.size() || out->failed())
            return R::err(Error::InvalidFormat);
        if (e.crc && zip::crc32(bytes) != *e.crc) return R::err(Error::InvalidFormat);
        return R::ok(std::move(bytes));
    }
};

Result<Archive, Error> Archive::parse(std::span<const u8> image) {
    using R = Result<Archive, Error>;
    // The archive itself, or the first signature in a self-extractor whose
    // header checks out (a stub can contain the signature bytes elsewhere).
    Error last = Error::InvalidFormat;
    const auto* begin = image.data();
    const auto* end = image.data() + image.size();
    for (const u8* p = begin; p + kSignatureHeaderSize <= end;) {
        p = std::search(p, end, std::begin(kSignature), std::end(kSignature));
        if (p == end) break;
        auto parsed = ArchiveParser::parse_at(image.subspan(static_cast<usize>(p - begin)));
        if (parsed.is_ok()) return parsed;
        last = parsed.error();
        ++p;
    }
    return R::err(last);
}

Result<std::vector<u8>, Error> Archive::extract(std::string_view name) const {
    for (const Entry& e : entries_) {
        if (!e.is_directory && same_name(e.name, name)) return ArchiveParser::extract(*this, e);
    }
    return Result<std::vector<u8>, Error>::err(Error::NotFound);
}

}  // namespace vitreo::compression::seven_zip
