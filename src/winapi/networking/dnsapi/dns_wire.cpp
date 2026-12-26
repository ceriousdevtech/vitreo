/// @file dns_wire.cpp
/// @brief DNS message parser and question encoder (see dns_wire.hpp).
///
/// Measured rules (net_staples_probe "extract" lines, x86 = x64):
///   - A message of 12 bytes or less is ERROR_INVALID_PARAMETER.
///   - A non-zero RCODE is DNS_ERROR_RCODE_* (9000 + RCODE) with no records.
///   - No answer, authority or additional record at all is
///     DNS_ERROR_BAD_PACKET; so is a name running out of the message, a
///     compression loop or record data past the end.
///   - A record whose data does not match its type (an A record of three
///     bytes, a name that leaves its data) fails the whole message with
///     ERROR_INVALID_DATA.
///   - NULL and NXT records are not reported.
///   - The answer section's CNAME records come first, in message order,
///     followed by every other record in message order. When the message is
///     cut short the sections parsed completely are kept (without those
///     CNAMEs) and the status is DNS_ERROR_BAD_PACKET.
///   - A character string longer than what is left of its record ends the
///     string list with one empty string.
///   - Bytes after the last record are ignored.

#include "dns_wire.hpp"

#include <cstdio>
#include <mutex>

namespace vitreo::winapi::dnswire {

namespace {

constexpr usize kHeaderSize = 12;

class Reader {
public:
    explicit Reader(std::span<const u8> message) : m_(message) {}

    [[nodiscard]] usize size() const noexcept { return m_.size(); }
    [[nodiscard]] bool has(usize at, usize count) const noexcept {
        return at <= m_.size() && count <= m_.size() - at;
    }
    [[nodiscard]] u8 u8_at(usize at) const noexcept { return m_[at]; }
    [[nodiscard]] u16 u16_at(usize at) const noexcept {
        return static_cast<u16>((m_[at] << 8) | m_[at + 1]);
    }
    [[nodiscard]] u32 u32_at(usize at) const noexcept {
        return (static_cast<u32>(u16_at(at)) << 16) | u16_at(at + 2);
    }

    /// A possibly compressed name at @p at; @p end receives the offset after
    /// its in-place part. False when it leaves the message or loops.
    [[nodiscard]] bool name(usize at, std::string& out, usize& end) const {
        out.clear();
        usize pos = at;
        bool jumped = false;
        usize jumps = 0;
        for (;;) {
            if (!has(pos, 1)) return false;
            const u8 len = m_[pos];
            if ((len & 0xC0) == 0xC0) {
                if (!has(pos, 2)) return false;
                const usize target = static_cast<usize>(((len & 0x3F) << 8) | m_[pos + 1]);
                if (!jumped) end = pos + 2;
                jumped = true;
                // A pointer must lead somewhere already read; anything else
                // can only loop (probe extract ptr-loop).
                if (target >= pos || ++jumps > 127) return false;
                pos = target;
                continue;
            }
            if ((len & 0xC0) != 0) return false;
            if (len == 0) {
                if (!jumped) end = pos + 1;
                if (out.empty()) out = ".";
                return true;
            }
            if (!has(pos + 1, len)) return false;
            if (!out.empty()) out.push_back('.');
            out.append(reinterpret_cast<const char*>(m_.data() + pos + 1), len);
            if (out.size() > 1024) return false;
            pos += 1 + len;
        }
    }

private:
    std::span<const u8> m_;
};

enum class RdataResult { Ok, Drop, Invalid };

/// The known types' data shapes; any other type is Raw with unknown_type.
RdataResult parse_rdata(const Reader& r, usize at, usize len, Record& rec) {
    const usize end = at + len;
    std::string name;
    usize next = 0;
    // A name inside the data must end inside it.
    const auto take_name = [&](usize pos, usize& after) -> bool {
        if (!r.name(pos, name, after) || after > end) return false;
        rec.names.push_back(name);
        return true;
    };
    const auto take_blob = [&](usize from) {
        for (usize i = from; i < end; ++i) rec.blob.push_back(r.u8_at(i));
    };
    switch (rec.type) {
    case kTypeA:
        if (len != 4) return RdataResult::Invalid;
        rec.shape = Shape::Address4;
        for (usize i = 0; i < 4; ++i) rec.address[i] = r.u8_at(at + i);
        return RdataResult::Ok;
    case kTypeAaaa:
        if (len != 16) return RdataResult::Invalid;
        rec.shape = Shape::Address6;
        for (usize i = 0; i < 16; ++i) rec.address[i] = r.u8_at(at + i);
        return RdataResult::Ok;
    case kTypeNs: case kTypeMd: case kTypeMf: case kTypeCname: case kTypeMb:
    case kTypeMg: case kTypeMr: case kTypePtr: case kTypeDname:
        rec.shape = Shape::OneName;
        return take_name(at, next) ? RdataResult::Ok : RdataResult::Invalid;
    case kTypeMinfo: case kTypeRp:
        rec.shape = Shape::TwoNames;
        if (!take_name(at, next) || !take_name(next, next)) return RdataResult::Invalid;
        return RdataResult::Ok;
    case kTypeMx: case kTypeAfsdb: case kTypeRt:
        if (len < 3) return RdataResult::Invalid;
        rec.shape = Shape::Preference;
        rec.numbers[0] = r.u16_at(at);
        return take_name(at + 2, next) ? RdataResult::Ok : RdataResult::Invalid;
    case kTypeSoa:
        rec.shape = Shape::Soa;
        if (!take_name(at, next) || !take_name(next, next) || next + 20 > end) {
            return RdataResult::Invalid;
        }
        for (usize i = 0; i < 5; ++i) rec.numbers[i] = r.u32_at(next + i * 4);
        return RdataResult::Ok;
    case kTypeText: case kTypeHinfo: case kTypeIsdn: case kTypeX25: {
        rec.shape = Shape::Strings;
        usize pos = at;
        while (pos < end) {
            const usize n = r.u8_at(pos);
            if (n > end - pos - 1) {
                rec.strings.emplace_back();   // probe extract txt-overrun
                break;
            }
            rec.strings.emplace_back();
            std::string& s = rec.strings.back();
            for (usize i = 0; i < n; ++i) s.push_back(static_cast<char>(r.u8_at(pos + 1 + i)));
            pos += 1 + n;
        }
        return RdataResult::Ok;
    }
    case kTypeSrv:
        if (len < 7) return RdataResult::Invalid;
        rec.shape = Shape::Srv;
        rec.numbers[0] = r.u16_at(at);       // wPriority
        rec.numbers[1] = r.u16_at(at + 2);   // wWeight
        rec.numbers[2] = r.u16_at(at + 4);   // wPort
        return take_name(at + 6, next) ? RdataResult::Ok : RdataResult::Invalid;
    case kTypeKey: case kTypeDnskey:
        if (len < 4) return RdataResult::Invalid;
        rec.shape = Shape::Key;
        rec.numbers[0] = r.u16_at(at);       // wFlags
        rec.numbers[1] = r.u8_at(at + 2);    // chProtocol
        rec.numbers[2] = r.u8_at(at + 3);    // chAlgorithm
        take_blob(at + 4);
        return RdataResult::Ok;
    case kTypeDs:
        if (len < 4) return RdataResult::Invalid;
        rec.shape = Shape::Key;
        rec.numbers[0] = r.u16_at(at);       // wKeyTag
        rec.numbers[1] = r.u8_at(at + 2);    // chAlgorithm
        rec.numbers[2] = r.u8_at(at + 3);    // chDigestType
        take_blob(at + 4);
        return RdataResult::Ok;
    case kTypeTlsa:
        if (len < 3) return RdataResult::Invalid;
        rec.shape = Shape::Tlsa;
        rec.numbers[0] = r.u8_at(at);
        rec.numbers[1] = r.u8_at(at + 1);
        rec.numbers[2] = r.u8_at(at + 2);
        take_blob(at + 3);
        return RdataResult::Ok;
    case kTypeSig: case kTypeRrsig:
        if (len < 18) return RdataResult::Invalid;
        rec.shape = Shape::Sig;
        rec.numbers[0] = r.u16_at(at);                                   // wTypeCovered
        rec.numbers[1] = (static_cast<u32>(r.u8_at(at + 2)) << 8) | r.u8_at(at + 3);  // algorithm, labels
        rec.numbers[2] = r.u32_at(at + 4);                               // dwOriginalTtl
        rec.numbers[3] = r.u32_at(at + 8);                               // dwExpiration
        rec.numbers[4] = r.u32_at(at + 12);                              // dwTimeSigned
        rec.blob.push_back(r.u8_at(at + 16));                            // wKeyTag (2 bytes)
        rec.blob.push_back(r.u8_at(at + 17));
        if (!take_name(at + 18, next)) return RdataResult::Invalid;
        take_blob(next);                                                 // signature after the key tag
        return RdataResult::Ok;
    case kTypeNsec:
        rec.shape = Shape::Nsec;
        if (!take_name(at, next)) return RdataResult::Invalid;
        take_blob(next);
        return RdataResult::Ok;
    case kTypeNaptr: {
        if (len < 4) return RdataResult::Invalid;
        rec.shape = Shape::Naptr;
        rec.numbers[0] = r.u16_at(at);       // wOrder
        rec.numbers[1] = r.u16_at(at + 2);   // wPreference
        usize pos = at + 4;
        for (int i = 0; i < 3; ++i) {        // flags, service, regexp
            if (pos >= end) return RdataResult::Invalid;
            const usize n = r.u8_at(pos);
            if (n > end - pos - 1) return RdataResult::Invalid;
            std::string s;
            for (usize k = 0; k < n; ++k) s.push_back(static_cast<char>(r.u8_at(pos + 1 + k)));
            rec.strings.push_back(std::move(s));
            pos += 1 + n;
        }
        return take_name(pos, next) ? RdataResult::Ok : RdataResult::Invalid;
    }
    case kTypeWks:
        if (len < 5) return RdataResult::Invalid;
        rec.shape = Shape::Wks;
        for (usize i = 0; i < 4; ++i) rec.address[i] = r.u8_at(at + i);
        rec.numbers[0] = r.u8_at(at + 4);    // chProtocol
        take_blob(at + 5);
        return RdataResult::Ok;
    case kTypeOpt:
        rec.shape = Shape::Opt;
        take_blob(at);
        return RdataResult::Ok;
    case kTypeAtma:
        rec.shape = Shape::Raw;
        take_blob(at);
        return RdataResult::Ok;
    case kTypeNull: case kTypeNxt:
        return RdataResult::Drop;
    case kTypeSvcb: case kTypeHttps: case kTypeTkey: case kTypeTsig: {
        // windnsdef.h gives these structured data (DNS_SVCB_DATA,
        // DNS_TKEY_DATA, DNS_TSIG_DATA) that Vitreo does not build yet; the
        // record fails as data Windows could not parse does.
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dnsapi!DnsExtractRecordsFromMessage: SVCB/HTTPS/TKEY/TSIG record data\n");
        });
        return RdataResult::Invalid;
    }
    default:
        rec.shape = Shape::Raw;
        rec.unknown_type = true;
        take_blob(at);
        return RdataResult::Ok;
    }
}

}  // namespace

u16 message_rcode(std::span<const u8> message) noexcept {
    return message.size() >= 4 ? static_cast<u16>(message[3] & 0x0F) : 0;
}

ParseResult parse_message(std::span<const u8> message, bool counts_in_host_order) {
    ParseResult result;
    if (message.size() <= kHeaderSize) {
        result.status = kErrorInvalidParameter;
        return result;
    }
    const Reader r(message);
    const auto count = [&](usize at) -> u32 {
        return counts_in_host_order ? static_cast<u32>(message[at] | (message[at + 1] << 8))
                                    : r.u16_at(at);
    };
    const u32 rcode = message_rcode(message);
    if (rcode != 0) {
        result.status = kDnsErrorRcodeBase + rcode;
        return result;
    }
    const u32 questions = count(4);
    const u32 section_counts[3] = {count(6), count(8), count(10)};
    if (section_counts[0] + section_counts[1] + section_counts[2] == 0) {
        result.status = kDnsErrorBadPacket;
        return result;
    }
    usize pos = kHeaderSize;
    std::string name;
    for (u32 q = 0; q < questions; ++q) {
        usize after = 0;
        if (!r.name(pos, name, after) || !r.has(after, 4)) {
            result.status = kDnsErrorBadPacket;
            return result;
        }
        pos = after + 4;
    }
    std::vector<Record> cnames;
    for (u32 s = 0; s < 3; ++s) {
        std::vector<Record> section;
        std::vector<Record> section_cnames;
        bool broken = false;
        for (u32 i = 0; i < section_counts[s] && !broken; ++i) {
            Record rec;
            usize after = 0;
            if (!r.name(pos, rec.name, after) || !r.has(after, 10)) { broken = true; break; }
            rec.type = r.u16_at(after);
            rec.klass = r.u16_at(after + 2);
            rec.ttl = r.u32_at(after + 4);
            const usize rdlen = r.u16_at(after + 8);
            const usize rdata = after + 10;
            if (!r.has(rdata, rdlen)) { broken = true; break; }
            rec.section = static_cast<Section>(s + 1);
            switch (parse_rdata(r, rdata, rdlen, rec)) {
            case RdataResult::Invalid:
                result.status = kErrorInvalidData;
                result.records.clear();
                return result;
            case RdataResult::Drop:
                break;
            case RdataResult::Ok:
                if (s == 0 && rec.type == kTypeCname) section_cnames.push_back(std::move(rec));
                else section.push_back(std::move(rec));
                break;
            }
            pos = rdata + rdlen;
        }
        if (broken) {
            result.status = kDnsErrorBadPacket;
            return result;
        }
        for (auto& rec : section) result.records.push_back(std::move(rec));
        for (auto& rec : section_cnames) cnames.push_back(std::move(rec));
    }
    if (!cnames.empty()) {
        result.records.insert(result.records.begin(), std::make_move_iterator(cnames.begin()),
                              std::make_move_iterator(cnames.end()));
    }
    return result;
}

bool encode_question(const std::string& utf8_name, u16 type, u16 xid, bool recursion_desired,
                     std::vector<u8>& out, bool& empty_name, usize& unwritten_at) {
    out.assign(kHeaderSize, 0);
    unwritten_at = std::string::npos;
    empty_name = utf8_name.empty();
    const bool root = utf8_name.empty() || utf8_name == ".";
    if (!root) {
        usize start = 0;
        usize total = 1;
        while (start < utf8_name.size()) {
            usize dot = utf8_name.find('.', start);
            if (dot == std::string::npos) dot = utf8_name.size();
            const usize len = dot - start;
            if (len == 0) return false;   // an empty label inside the name ("a..b")
            // The label bytes are copied before its length is checked
            // (probe wq of a 64-byte label: the bytes are there, the length
            // byte is not).
            const usize at = out.size();
            out.push_back(0);
            out.insert(out.end(), utf8_name.begin() + static_cast<std::ptrdiff_t>(start),
                       utf8_name.begin() + static_cast<std::ptrdiff_t>(dot));
            total += 1 + len;
            if (len > 63 || total > 255) {
                unwritten_at = at;   // the length byte is never written
                return false;
            }
            out[at] = static_cast<u8>(len);
            start = dot + 1;
        }
    }
    out.push_back(0);
    out.push_back(static_cast<u8>(type >> 8));
    out.push_back(static_cast<u8>(type));
    out.push_back(0);
    out.push_back(1);   // class IN
    out[0] = static_cast<u8>(xid >> 8);
    out[1] = static_cast<u8>(xid);
    out[2] = recursion_desired ? 0x01 : 0x00;   // RD
    out[5] = 1;                                  // QDCOUNT
    return true;
}

}  // namespace vitreo::winapi::dnswire
