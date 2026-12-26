/// @file dns_records.cpp
/// @brief DNS_RECORD list images (see dns_records.hpp).

#include "dns_records.hpp"

#include <cstring>

namespace vitreo::winapi::dnsrec {

namespace {

using dnswire::Record;
using dnswire::Shape;

class Blob {
public:
    explicit Blob(bool is64) : ptr_(is64 ? 8u : 4u) {}
    [[nodiscard]] usize ptr() const noexcept { return ptr_; }
    [[nodiscard]] usize reserve(usize size, usize align) {
        const usize off = (bytes_.size() + align - 1) & ~(align - 1);
        bytes_.resize(off + size, 0);
        return off;
    }
    template <typename T> void put(usize off, T v) { std::memcpy(bytes_.data() + off, &v, sizeof(T)); }
    void put_bytes(usize off, const void* data, usize n) { if (n) std::memcpy(bytes_.data() + off, data, n); }
    void pointer(usize slot, usize target) { fixups_.emplace_back(slot, target); }
    ListImage finish(usize count) && { return ListImage{std::move(bytes_), std::move(fixups_), count}; }
private:
    usize ptr_;
    std::vector<u8> bytes_;
    std::vector<std::pair<usize, usize>> fixups_;
};

/// Bytes a string occupies in the record's character set, terminator included.
usize string_bytes(const std::string& s, CharSet cs) {
    if (cs == CharSet::Unicode) return (utf8_to_utf16(s).size() + 1) * 2;
    if (cs == CharSet::Ansi) return utf8_to_utf16(s).size() + 1;
    return s.size() + 1;
}

/// Append @p s in the character set; returns its offset.
usize put_string(Blob& blob, const std::string& s, CharSet cs) {
    if (cs == CharSet::Unicode) {
        const auto w = utf8_to_utf16(s);
        const usize off = blob.reserve((w.size() + 1) * 2, 2);
        blob.put_bytes(off, w.data(), w.size() * 2);
        return off;
    }
    if (cs == CharSet::Ansi) {
        // CP_ACP: ASCII survives, anything else is the default character.
        const auto w = utf8_to_utf16(s);
        const usize off = blob.reserve(w.size() + 1, 1);
        for (usize i = 0; i < w.size(); ++i) {
            const u8 c = w[i] < 0x80 ? static_cast<u8>(w[i]) : static_cast<u8>('?');
            blob.put<u8>(off + i, c);
        }
        return off;
    }
    const usize off = blob.reserve(s.size() + 1, 1);
    blob.put_bytes(off, s.data(), s.size());
    return off;
}

/// The size of the type's DNS_*_DATA structure (windnsdef.h; probe sizeof
/// lines), counting the variable tail it carries inline.
usize data_size(const Record& r, usize P) {
    switch (r.shape) {
    case Shape::Address4: return 4;
    case Shape::Address6: return 16;
    case Shape::OneName: return P;
    case Shape::TwoNames: return 2 * P;
    case Shape::Preference: return P == 8 ? 16 : 8;
    case Shape::Soa: return P == 8 ? 40 : 28;
    case Shape::Strings: return P + r.strings.size() * P;   // dwStringCount (+pad) + array
    case Shape::Srv: return P == 8 ? 16 : 12;
    case Shape::Key: return 8 + r.blob.size();
    case Shape::Tlsa: return 9 + r.blob.size();
    case Shape::Sig: return (P == 8 ? 32 : 24) + (r.blob.size() - 2);
    case Shape::Nsec: return P + 4 + r.blob.size();
    case Shape::Naptr: return P == 8 ? 40 : 20;
    case Shape::Wks: return 5 + r.blob.size();
    case Shape::Opt: return 4 + r.blob.size();
    case Shape::Raw: return r.blob.size();
    }
    return 0;
}

}  // namespace

std::u16string utf8_to_utf16(const std::string& in) {
    std::u16string out;
    for (usize i = 0; i < in.size();) {
        const u8 c = static_cast<u8>(in[i]);
        u32 cp = 0xFFFD;
        usize len = 1;
        const auto cont = [&](usize k) { return i + k < in.size() && (static_cast<u8>(in[i + k]) & 0xC0) == 0x80; };
        if (c < 0x80) { cp = c; }
        else if ((c >> 5) == 6 && cont(1)) { cp = ((c & 0x1Fu) << 6) | (static_cast<u8>(in[i + 1]) & 0x3Fu); len = 2; }
        else if ((c >> 4) == 14 && cont(1) && cont(2)) {
            cp = ((c & 0x0Fu) << 12) | ((static_cast<u8>(in[i + 1]) & 0x3Fu) << 6) | (static_cast<u8>(in[i + 2]) & 0x3Fu);
            len = 3;
        } else if ((c >> 3) == 30 && cont(1) && cont(2) && cont(3)) {
            cp = ((c & 0x07u) << 18) | ((static_cast<u8>(in[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<u8>(in[i + 2]) & 0x3Fu) << 6) | (static_cast<u8>(in[i + 3]) & 0x3Fu);
            len = 4;
        }
        i += len;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::string utf16_to_utf8(const std::u16string& in) {
    std::string out;
    for (usize i = 0; i < in.size(); ++i) {
        u32 cp = in[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < in.size() && in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (in[i + 1] - 0xDC00);
            ++i;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        if (cp < 0x80) out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

ListImage build_list(const std::vector<Record>& records, bool is64, CharSet cs,
                     const ExtraFlags& extra) {
    Blob blob(is64);
    const usize P = blob.ptr();
    const usize header = 2 * P + 16;
    usize previous = static_cast<usize>(-1);
    for (usize index = 0; index < records.size(); ++index) {
        const Record& r = records[index];
        const usize dsize = data_size(r, P);
        const usize rec = blob.reserve(header + dsize, 8);
        const usize data = rec + header;
        if (previous != static_cast<usize>(-1)) blob.pointer(previous, rec);   // pNext
        previous = rec;
        const usize name = put_string(blob, r.name, cs);
        blob.pointer(rec + P, name);
        blob.put<u16>(rec + 2 * P, r.type);
        u32 flags = static_cast<u32>(r.section) | (static_cast<u32>(cs) << 3);
        if (r.unknown_type) flags |= kFlagUnknownType;
        if (extra) flags |= extra(r, index);
        blob.put<u32>(rec + 2 * P + 4, flags);
        blob.put<u32>(rec + 2 * P + 8, r.ttl);
        blob.put<u32>(rec + 2 * P + 12, r.klass);
        usize names_bytes = 0;
        for (const auto& n : r.names) names_bytes += string_bytes(n, cs);
        usize length = dsize;
        const auto name_at = [&](usize slot, usize which) {
            blob.pointer(slot, put_string(blob, r.names[which], cs));
        };
        switch (r.shape) {
        case Shape::Address4: blob.put_bytes(data, r.address.data(), 4); break;
        case Shape::Address6: blob.put_bytes(data, r.address.data(), 16); break;
        case Shape::OneName:
            name_at(data, 0);
            length += names_bytes;
            break;
        case Shape::TwoNames:
            name_at(data, 0);
            name_at(data + P, 1);
            length += names_bytes;
            break;
        case Shape::Preference:
            name_at(data, 0);
            blob.put<u16>(data + P, static_cast<u16>(r.numbers[0]));
            length += names_bytes;
            break;
        case Shape::Soa:
            name_at(data, 0);
            name_at(data + P, 1);
            for (usize i = 0; i < 5; ++i) blob.put<u32>(data + 2 * P + i * 4, r.numbers[i]);
            length += names_bytes;
            break;
        case Shape::Strings: {
            blob.put<u32>(data, static_cast<u32>(r.strings.size()));
            for (usize i = 0; i < r.strings.size(); ++i) {
                blob.pointer(data + P + i * P, put_string(blob, r.strings[i], cs));
            }
            break;
        }
        case Shape::Srv:
            name_at(data, 0);
            blob.put<u16>(data + P, static_cast<u16>(r.numbers[0]));
            blob.put<u16>(data + P + 2, static_cast<u16>(r.numbers[1]));
            blob.put<u16>(data + P + 4, static_cast<u16>(r.numbers[2]));
            length += names_bytes;
            break;
        case Shape::Key:
            blob.put<u16>(data, static_cast<u16>(r.numbers[0]));
            blob.put<u8>(data + 2, static_cast<u8>(r.numbers[1]));
            blob.put<u8>(data + 3, static_cast<u8>(r.numbers[2]));
            blob.put<u16>(data + 4, static_cast<u16>(r.blob.size()));
            blob.put_bytes(data + 8, r.blob.data(), r.blob.size());
            break;
        case Shape::Tlsa:
            blob.put<u8>(data, static_cast<u8>(r.numbers[0]));
            blob.put<u8>(data + 1, static_cast<u8>(r.numbers[1]));
            blob.put<u8>(data + 2, static_cast<u8>(r.numbers[2]));
            blob.put<u16>(data + 4, static_cast<u16>(r.blob.size()));
            blob.put_bytes(data + 9, r.blob.data(), r.blob.size());
            break;
        case Shape::Sig: {
            blob.put<u16>(data, static_cast<u16>(r.numbers[0]));
            blob.put<u8>(data + 2, static_cast<u8>(r.numbers[1] >> 8));
            blob.put<u8>(data + 3, static_cast<u8>(r.numbers[1]));
            blob.put<u32>(data + 4, r.numbers[2]);
            blob.put<u32>(data + 8, r.numbers[3]);
            blob.put<u32>(data + 12, r.numbers[4]);
            blob.put<u16>(data + 16, static_cast<u16>((r.blob[0] << 8) | r.blob[1]));
            blob.put<u16>(data + 18, static_cast<u16>(r.blob.size() - 2));
            const usize signer = P == 8 ? 24 : 20;
            name_at(data + signer, 0);
            blob.put_bytes(data + signer + P, r.blob.data() + 2, r.blob.size() - 2);
            length += names_bytes;
            break;
        }
        case Shape::Nsec:
            name_at(data, 0);
            blob.put<u16>(data + P, static_cast<u16>(r.blob.size()));
            blob.put_bytes(data + P + 4, r.blob.data(), r.blob.size());
            length += names_bytes;
            break;
        case Shape::Naptr: {
            blob.put<u16>(data, static_cast<u16>(r.numbers[0]));
            blob.put<u16>(data + 2, static_cast<u16>(r.numbers[1]));
            const usize first = P == 8 ? 8 : 4;
            usize strings_bytes = 0;
            for (usize i = 0; i < 3; ++i) {
                blob.pointer(data + first + i * P, put_string(blob, r.strings[i], cs));
                strings_bytes += string_bytes(r.strings[i], cs);
            }
            name_at(data + first + 3 * P, 0);
            length += names_bytes + strings_bytes;
            break;
        }
        case Shape::Wks:
            blob.put_bytes(data, r.address.data(), 4);
            blob.put<u8>(data + 4, static_cast<u8>(r.numbers[0]));
            blob.put_bytes(data + 5, r.blob.data(), r.blob.size());
            break;
        case Shape::Opt:
            blob.put<u16>(data, static_cast<u16>(r.blob.size()));
            blob.put_bytes(data + 4, r.blob.data(), r.blob.size());
            break;
        case Shape::Raw:
            blob.put_bytes(data, r.blob.data(), r.blob.size());
            break;
        }
        blob.put<u16>(rec + 2 * P + 2, static_cast<u16>(length));
    }
    return std::move(blob).finish(records.size());
}

std::vector<u8> resolve(const ListImage& image, u64 base, bool is64) {
    std::vector<u8> out = image.bytes;
    for (const auto& [slot, target] : image.fixups) {
        const u64 value = base + target;
        if (is64) std::memcpy(out.data() + slot, &value, 8);
        else { const u32 v = static_cast<u32>(value); std::memcpy(out.data() + slot, &v, 4); }
    }
    return out;
}

}  // namespace vitreo::winapi::dnsrec
