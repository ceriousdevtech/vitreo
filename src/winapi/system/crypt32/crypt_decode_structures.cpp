// SPDX-License-Identifier: LGPL-2.1-only
/// @file crypt_decode_structures.cpp
/// @brief CryptDecodeObjectEx: certificate structures (see the header).

#include "winapi/system/crypt32/crypt_decode_structures.hpp"

#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/system/crypt32/x509_parse.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace vitreo::winapi::inline crypt32 {
namespace {

using Bytes = std::span<const u8>;

// winerror.h
constexpr u32 kCryptEAsn1Large = 0x80093104u;
constexpr u32 kCryptENotCharString = 0x80092024u;

// CERT_RDN_* value types (wincrypt.h) of the string tags.
constexpr u32 kRdnEncodedBlob = 1;
constexpr u32 kRdnOctetString = 2;
constexpr u32 kRdnT61String = 5;
constexpr u32 kRdnUniversalString = 11;
constexpr u32 kRdnBmpString = 12;
constexpr u32 kRdnUtf8String = 13;

u32 rdn_value_type(u8 tag) {
    switch (tag) {
    case 0x04: return kRdnOctetString;
    case 0x0c: return kRdnUtf8String;
    case 0x12: return 3;   // NumericString
    case 0x13: return 4;   // PrintableString
    case 0x14: return kRdnT61String;
    case 0x15: return 6;   // VideotexString
    case 0x16: return 7;   // IA5String
    case 0x19: return 8;   // GraphicString
    case 0x1a: return 9;   // VisibleString
    case 0x1b: return 10;  // GeneralString
    case 0x1c: return kRdnUniversalString;
    case 0x1e: return kRdnBmpString;
    default: return kRdnEncodedBlob;
    }
}

void append_utf16(std::vector<u8>& out, u32 unit) {
    out.push_back(static_cast<u8>(unit));
    out.push_back(static_cast<u8>(unit >> 8));
}

/// The outermost element: a wrong tag is reported before a bad length.
u32 outer(Bytes bytes, u8 tag, x509::Element& out) {
    if (bytes.empty()) return x509::kCryptEAsn1Eod;
    if (bytes[0] != tag) return x509::kCryptEAsn1BadTag;
    return x509::next_element(bytes, out);
}

class Decoder {
public:
    Decoder(const EncodedObject& object, GuestBlock& block)
        : m_object(object), m_block(block), m_ptr(block.pointer_size()) {}

    [[nodiscard]] u32 last_error() const { return m_last_error; }
    [[nodiscard]] const char* unimplemented() const { return m_unimplemented; }

    /// A name's value on its own (CERT_NAME_VALUE).
    u32 name_value(bool unicode) {
        Bytes rest = m_object.bytes;
        x509::Element value;
        // Measured: data that holds no whole element fails with last error 0.
        if (x509::next_element(rest, value) != 0) return kNoElement;
        const u32 type = rdn_value_type(value.tag);
        if (unicode && (type == kRdnEncodedBlob || type == kRdnOctetString)) return kCryptENotCharString;
        const u32 at = m_block.reserve(3 * m_ptr, 1);
        put_value(at, at + m_ptr, value, unicode);
        return 0;
    }

    /// Name ::= SEQUENCE OF SET OF SEQUENCE { type OID, value ANY }
    /// -> CERT_NAME_INFO {cRDN, rgRDN} -> CERT_RDN {cRDNAttr, rgRDNAttr}
    /// -> CERT_RDN_ATTR {pszObjId, dwValueType, Value}.
    u32 name(bool unicode) {
        x509::Element sequence;
        if (const u32 error = outer(m_object.bytes, 0x30, sequence)) return error;
        std::vector<x509::Element> rdns;
        if (const u32 error = list_of(sequence.content, 0x31, rdns)) return error;
        const u32 header = m_block.reserve(2 * m_ptr, 1);
        const u32 array = put_array(header, rdns.size(), 2 * m_ptr);
        for (usize i = 0; i < rdns.size(); ++i) {
            std::vector<x509::Element> attributes;
            if (const u32 error = list_of(rdns[i].content, 0x30, attributes)) return error;
            const u32 rdn = array + static_cast<u32>(i) * 2 * m_ptr;
            const u32 entries = put_array(rdn, attributes.size(), 4 * m_ptr);
            for (usize k = 0; k < attributes.size(); ++k) {
                Bytes rest = attributes[k].content;
                x509::Element type, value;
                if (const u32 error = field(rest, 0x06, type)) return error;
                if (const u32 error = x509::next_element(rest, value)) return error;
                if (!rest.empty()) return x509::kCryptEAsn1Corrupt;
                const u32 entry = entries + static_cast<u32>(k) * 4 * m_ptr;
                put_oid(entry, type.content);
                put_value(entry + m_ptr, entry + 2 * m_ptr, value, unicode);
            }
        }
        return 0;
    }

    /// GeneralNames ::= SEQUENCE OF GeneralName -> CERT_ALT_NAME_INFO.
    u32 alternate_name() {
        x509::Element sequence;
        if (const u32 error = outer(m_object.bytes, 0x30, sequence)) return error;
        return alternate_names(m_block.reserve(2 * m_ptr, 1), sequence.content);
    }

    /// AuthorityKeyIdentifier ::= SEQUENCE { [0] keyIdentifier,
    /// [1] authorityCertIssuer, [2] authorityCertSerialNumber }, all optional.
    /// CERT_AUTHORITY_KEY_ID_INFO keeps the issuer encoded, ..._ID2_INFO
    /// decodes it as alternate names.
    u32 authority_key_id(bool decode_issuer) {
        x509::Element sequence;
        if (const u32 error = outer(m_object.bytes, 0x30, sequence)) return error;
        Bytes rest = sequence.content;
        std::optional<x509::Element> key, issuer, serial;
        for (auto [tag, slot] : {std::pair{u8{0x80}, &key}, {u8{0xa1}, &issuer}, {u8{0x82}, &serial}}) {
            if (rest.empty() || rest[0] != tag) continue;
            if (const u32 error = x509::next_element(rest, slot->emplace())) return error;
        }
        if (!rest.empty()) return x509::kCryptEAsn1Corrupt;
        const u32 header = m_block.reserve(6 * m_ptr, 1);
        if (key) put_blob(header, key->content);
        if (issuer && decode_issuer) {
            if (const u32 error = alternate_names(header + 2 * m_ptr, issuer->content)) return error;
        } else if (issuer) {
            put_blob(header + 2 * m_ptr, issuer->content);
        }
        // CRYPT_INTEGER_BLOB: every octet of the INTEGER, least significant first.
        if (serial) {
            put_copy(header + 4 * m_ptr, {serial->content.rbegin(), serial->content.rend()});
        }
        return 0;
    }

    /// certificatePolicies ::= SEQUENCE OF SEQUENCE { policyIdentifier OID,
    /// policyQualifiers SEQUENCE OF SEQUENCE { id OID, qualifier ANY } }.
    u32 policies() {
        x509::Element sequence;
        if (const u32 error = outer(m_object.bytes, 0x30, sequence)) return error;
        std::vector<x509::Element> policies;
        if (const u32 error = list_of(sequence.content, 0x30, policies)) return error;
        const u32 header = m_block.reserve(2 * m_ptr, 1);
        if (policies.empty()) return 0;  // rgPolicyInfo stays NULL
        const u32 array = put_array(header, policies.size(), 3 * m_ptr);
        for (usize i = 0; i < policies.size(); ++i) {
            Bytes rest = policies[i].content;
            x509::Element id;
            if (const u32 error = field(rest, 0x06, id)) return error;
            const u32 entry = array + static_cast<u32>(i) * 3 * m_ptr;
            put_oid(entry, id.content);
            if (rest.empty()) continue;
            x509::Element list;
            if (const u32 error = field(rest, 0x30, list)) return error;
            if (!rest.empty()) return x509::kCryptEAsn1Corrupt;
            std::vector<x509::Element> qualifiers;
            if (const u32 error = list_of(list.content, 0x30, qualifiers)) return error;
            const u32 records = put_array(entry + m_ptr, qualifiers.size(), 3 * m_ptr);
            for (usize k = 0; k < qualifiers.size(); ++k) {
                Bytes body = qualifiers[k].content;
                x509::Element type;
                if (const u32 error = field(body, 0x06, type)) return error;
                const u32 record = records + static_cast<u32>(k) * 3 * m_ptr;
                put_oid(record, type.content);
                if (!body.empty()) put_blob(record + m_ptr, body);  // the qualifier as it is encoded
            }
        }
        return 0;
    }

    /// basicConstraints ::= SEQUENCE { cA BOOLEAN, pathLenConstraint INTEGER }
    /// -> {BOOL fCA; BOOL fPathLenConstraint; DWORD dwPathLenConstraint}.
    u32 basic_constraints() {
        x509::Element sequence;
        if (const u32 error = outer(m_object.bytes, 0x30, sequence)) return error;
        Bytes rest = sequence.content;
        const u32 at = m_block.reserve(12, 1);
        x509::Element value;
        if (!rest.empty() && rest[0] == 0x01) {
            if (const u32 error = x509::next_element(rest, value)) return error;
            const bool ca = std::any_of(value.content.begin(), value.content.end(), [](u8 b) { return b != 0; });
            m_block.put_u32(at, ca ? 1u : 0u);
        }
        if (!rest.empty() && rest[0] == 0x02) {
            if (const u32 error = x509::next_element(rest, value)) return error;
            if (value.content.size() > 4) return kCryptEAsn1Large;
            u32 length = !value.content.empty() && (value.content[0] & 0x80) != 0 ? ~0u : 0u;
            for (const u8 b : value.content) length = (length << 8) | b;
            m_block.put_u32(at + 4, 1);
            m_block.put_u32(at + 8, length);
        }
        return rest.empty() ? 0u : x509::kCryptEAsn1Corrupt;
    }

    /// BIT STRING -> CRYPT_BIT_BLOB {cbData, pbData, cUnusedBits}. Copied
    /// even with CRYPT_DECODE_NOCOPY_FLAG, because the unused bits are cleared.
    u32 bits() {
        x509::Element string;
        if (const u32 error = outer(m_object.bytes, 0x03, string)) return error;
        const u32 at = m_block.reserve(3 * m_ptr, 1);
        if (string.content.size() < 2) return 0;
        const u32 unused = string.content[0];
        if (unused > 7) return x509::kCryptEAsn1Corrupt;
        std::vector<u8> data(string.content.begin() + 1, string.content.end());
        data.back() = static_cast<u8>(data.back() & (0xffu << unused));
        put_copy(at, data);
        m_block.put_u32(at + 2 * m_ptr, unused);
        return 0;
    }

    u32 octets() {
        x509::Element string;
        if (const u32 error = outer(m_object.bytes, 0x04, string)) return error;
        put_blob(m_block.reserve(2 * m_ptr, 1), string.content);
        return 0;
    }

    /// SubjectPublicKeyInfo -> CERT_PUBLIC_KEY_INFO {{pszObjId, Parameters},
    /// PublicKey {cbData, pbData, cUnusedBits}}.
    u32 public_key_info() {
        x509::Element sequence;
        if (const u32 error = outer(m_object.bytes, 0x30, sequence)) return error;
        Bytes rest = sequence.content;
        x509::Element algorithm, key, id;
        if (const u32 error = field(rest, 0x30, algorithm)) return error;
        if (const u32 error = field(rest, 0x03, key)) return error;
        if (!rest.empty()) return x509::kCryptEAsn1Corrupt;
        Bytes parameters = algorithm.content;
        if (const u32 error = field(parameters, 0x06, id)) return error;
        const u32 at = m_block.reserve(6 * m_ptr, 1);
        put_oid(at, id.content);
        if (!parameters.empty()) put_blob(at + m_ptr, parameters);
        if (!key.content.empty()) {
            put_blob(at + 3 * m_ptr, key.content.subspan(1));
            m_block.put_u32(at + 5 * m_ptr, key.content[0]);
        }
        return 0;
    }

    /// "There is no element here": a failure that reports last error 0.
    static constexpr u32 kNoElement = ~0u;
    /// The case is named by unimplemented().
    static constexpr u32 kUnimplemented = ~0u - 1;

private:
    /// A required field: running out is ASN1_EOD, another tag ASN1_BADTAG.
    static u32 field(Bytes& rest, u8 tag, x509::Element& out) {
        if (const u32 error = x509::next_element(rest, out)) return error;
        return out.tag == tag ? 0u : x509::kCryptEAsn1BadTag;
    }

    static u32 list_of(Bytes rest, u8 tag, std::vector<x509::Element>& out) {
        while (!rest.empty()) {
            if (const u32 error = field(rest, tag, out.emplace_back())) return error;
        }
        return 0;
    }

    /// Out-of-line data: each piece takes a multiple of eight bytes at both
    /// pointer widths, wherever the piece before it ended.
    u32 put_item(Bytes bytes, u32 terminator = 0) {
        const u32 used = static_cast<u32>(bytes.size()) + terminator;
        const u32 at = m_block.add_bytes(bytes, 1);
        (void)m_block.reserve(((used + 7u) & ~7u) - static_cast<u32>(bytes.size()), 1);
        return at;
    }

    /// {count, pointer} at @p at and the array itself. An empty array's
    /// pointer is not NULL: it is where the array would start.
    u32 put_array(u32 at, usize count, u32 entry_size) {
        m_block.put_u32(at, static_cast<u32>(count));
        const u32 array = m_block.reserve((static_cast<u32>(count) * entry_size + 7u) & ~7u, 1);
        m_block.put_ptr(at + m_ptr, array);
        return array;
    }

    void put_oid(u32 at, Bytes content) {
        const std::string text = x509::oid_to_string(content);
        m_block.put_ptr(at, put_item({reinterpret_cast<const u8*>(text.data()), text.size()}, 1));
    }

    void put_copy(u32 at, const std::vector<u8>& bytes) {
        m_block.put_u32(at, static_cast<u32>(bytes.size()));
        if (!bytes.empty()) m_block.put_ptr(at + m_ptr, put_item(bytes));
    }

    /// A blob whose octets are part of the input. Without copying, one that is
    /// there but empty still points at its place.
    void put_blob(u32 at, Bytes bytes) {
        m_block.put_u32(at, static_cast<u32>(bytes.size()));
        if (m_object.no_copy) {
            m_block.put_value(at + m_ptr, m_object.address + static_cast<u64>(bytes.data() - m_object.bytes.data()));
        } else if (!bytes.empty()) {
            m_block.put_ptr(at + m_ptr, put_item(bytes));
        }
    }

    /// dwValueType at @p type_at and the Value blob at @p blob_at. Strings
    /// carry a UTF-16 terminator that cbData does not count.
    void put_value(u32 type_at, u32 blob_at, const x509::Element& value, bool unicode) {
        const u32 type = rdn_value_type(value.tag);
        m_block.put_u32(type_at, type);
        if (type == kRdnEncodedBlob && !unicode) {
            put_blob(blob_at, value.whole);
            return;
        }
        const Bytes text = type == kRdnEncodedBlob ? value.whole : value.content;
        std::vector<u8> out;
        if (type == kRdnBmpString) {
            for (usize i = 0; i + 1 < text.size(); i += 2) append_utf16(out, (u32{text[i]} << 8) | text[i + 1]);
        } else if (type == kRdnUtf8String) {
            for (const char16_t c : utf8_to_utf16_lossy(as_text(text))) append_utf16(out, c);
        } else if (type == kRdnUniversalString) {
            for (usize i = 0; i + 3 < text.size(); i += 4) {
                const u32 c = (u32{text[i]} << 24) | (u32{text[i + 1]} << 16) | (u32{text[i + 2]} << 8) | text[i + 3];
                if (!unicode) {
                    append_utf16(out, c & 0xffffu);
                    append_utf16(out, c >> 16);
                } else if (c >= 0x10000 && c <= 0x10ffff) {
                    append_utf16(out, 0xd800u + ((c - 0x10000u) >> 10));
                    append_utf16(out, 0xdc00u + ((c - 0x10000u) & 0x3ffu));
                } else {
                    append_utf16(out, c > 0xffff ? 0xfffdu : c);
                }
            }
        } else if (!unicode || type == kRdnEncodedBlob || type == kRdnOctetString) {
            out.assign(text.begin(), text.end());
        } else {
            // Windows reads a TeletexString as UTF-8 and, when it is not,
            // as Latin-1; the failed attempt's last error stays.
            std::optional<std::u16string> decoded;
            if (type == kRdnT61String) {
                decoded = utf8_to_utf16_strict(as_text(text));
                if (!decoded) m_last_error = err::kNoUnicodeTranslation;
            }
            if (decoded) {
                for (const char16_t c : *decoded) append_utf16(out, c);
            } else {
                for (const u8 c : text) append_utf16(out, c);
            }
        }
        m_block.put_u32(blob_at, static_cast<u32>(out.size()));
        m_block.put_ptr(blob_at + m_ptr, put_item(out, 2));
    }

    static std::string_view as_text(Bytes bytes) {
        return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }

    /// The CERT_ALT_NAME_INFO at @p header: {cAltEntry, rgAltEntry} and one
    /// {dwAltNameChoice, union} per GeneralName. The choice is the name's
    /// context tag plus one.
    u32 alternate_names(u32 header, Bytes content) {
        std::vector<x509::Element> names;
        while (!content.empty()) {
            if (const u32 error = x509::next_element(content, names.emplace_back())) return error;
            const u8 tag = names.back().tag;
            if ((tag & 0xc0) != 0x80 || (tag & 0x1f) > 8) return x509::kCryptEAsn1BadTag;
        }
        const u32 entries = put_array(header, names.size(), 3 * m_ptr);
        for (usize i = 0; i < names.size(); ++i) {
            const Bytes value = names[i].content;
            const u32 entry = entries + static_cast<u32>(i) * 3 * m_ptr;
            const u32 choice = (names[i].tag & 0x1fu) + 1u;
            const u32 member = entry + m_ptr;
            m_block.put_u32(entry, choice);
            switch (choice) {
            case 1: {  // CERT_ALT_NAME_OTHER_NAME -> CERT_OTHER_NAME {pszObjId, Value}
                Bytes rest = value;
                x509::Element type, wrapped;
                if (const u32 error = field(rest, 0x06, type)) return error;
                if (const u32 error = field(rest, 0xa0, wrapped)) return error;
                const u32 other = m_block.reserve((3 * m_ptr + 7u) & ~7u, 1);
                m_block.put_ptr(member, other);
                put_oid(other, type.content);
                put_blob(other + m_ptr, wrapped.content);
                break;
            }
            case 2:    // CERT_ALT_NAME_RFC822_NAME
            case 3:    // CERT_ALT_NAME_DNS_NAME
            case 7: {  // CERT_ALT_NAME_URL
                // IA5String: one octet above 0x7f makes the string empty.
                std::vector<u8> text;
                if (std::all_of(value.begin(), value.end(), [](u8 c) { return c < 0x80; })) {
                    for (const u8 c : value) append_utf16(text, c);
                } else {
                    m_last_error = err::kNoUnicodeTranslation;
                }
                m_block.put_ptr(member, put_item(text, 2));
                break;
            }
            case 5:    // CERT_ALT_NAME_DIRECTORY_NAME: the encoded Name
            case 8:    // CERT_ALT_NAME_IP_ADDRESS
                put_blob(member, value);
                break;
            case 9:    // CERT_ALT_NAME_REGISTERED_ID
                put_oid(member, value);
                break;
            default:   // x400Address and ediPartyName have no CERT_ALT_NAME_ENTRY member
                m_unimplemented = choice == 4 ? "CERT_ALT_NAME choice 4" : "CERT_ALT_NAME choice 6";
                return kUnimplemented;
            }
        }
        return 0;
    }

    const EncodedObject& m_object;
    GuestBlock& m_block;
    u32 m_ptr;
    u32 m_last_error{0};
    const char* m_unimplemented{nullptr};
};

} // namespace

std::optional<CertStructure> certificate_structure(u32 type_number) {
    switch (static_cast<CertStructure>(type_number)) {
    case CertStructure::NameValue:
    case CertStructure::Name:
    case CertStructure::PublicKeyInfo:
    case CertStructure::AuthorityKeyId:
    case CertStructure::AlternateName:
    case CertStructure::KeyUsage:
    case CertStructure::BasicConstraints2:
    case CertStructure::CertPolicies:
    case CertStructure::UnicodeName:
    case CertStructure::UnicodeNameValue:
    case CertStructure::OctetString:
    case CertStructure::Bits:
    case CertStructure::AuthorityKeyId2: return static_cast<CertStructure>(type_number);
    }
    return std::nullopt;
}

std::optional<CertStructure> certificate_structure(std::string_view oid) {
    static constexpr struct { std::string_view oid; CertStructure structure; } kExtensions[] = {
        {"2.5.29.1", CertStructure::AuthorityKeyId},      // szOID_AUTHORITY_KEY_IDENTIFIER
        {"2.5.29.7", CertStructure::AlternateName},       // szOID_SUBJECT_ALT_NAME
        {"2.5.29.8", CertStructure::AlternateName},       // szOID_ISSUER_ALT_NAME
        {"2.5.29.14", CertStructure::OctetString},        // szOID_SUBJECT_KEY_IDENTIFIER
        {"2.5.29.15", CertStructure::KeyUsage},           // szOID_KEY_USAGE
        {"2.5.29.17", CertStructure::AlternateName},      // szOID_SUBJECT_ALT_NAME2
        {"2.5.29.18", CertStructure::AlternateName},      // szOID_ISSUER_ALT_NAME2
        {"2.5.29.19", CertStructure::BasicConstraints2},  // szOID_BASIC_CONSTRAINTS2
        {"2.5.29.32", CertStructure::CertPolicies},       // szOID_CERT_POLICIES
        {"2.5.29.35", CertStructure::AuthorityKeyId2},    // szOID_AUTHORITY_KEY_IDENTIFIER2
    };
    for (const auto& extension : kExtensions) {
        if (extension.oid == oid) return extension.structure;
    }
    return std::nullopt;
}

DecodeStatus decode_certificate_structure(CertStructure structure, const EncodedObject& object,
                                          GuestBlock& block) {
    Decoder decoder(object, block);
    const u32 error = [&]() -> u32 {
        switch (structure) {
        case CertStructure::NameValue: return decoder.name_value(false);
        case CertStructure::UnicodeNameValue: return decoder.name_value(true);
        case CertStructure::Name: return decoder.name(false);
        case CertStructure::UnicodeName: return decoder.name(true);
        case CertStructure::PublicKeyInfo: return decoder.public_key_info();
        case CertStructure::AuthorityKeyId: return decoder.authority_key_id(false);
        case CertStructure::AuthorityKeyId2: return decoder.authority_key_id(true);
        case CertStructure::AlternateName: return decoder.alternate_name();
        case CertStructure::BasicConstraints2: return decoder.basic_constraints();
        case CertStructure::CertPolicies: return decoder.policies();
        case CertStructure::KeyUsage:
        case CertStructure::Bits: return decoder.bits();
        case CertStructure::OctetString: return decoder.octets();
        }
        return x509::kCryptEAsn1Corrupt;
    }();
    if (error == Decoder::kNoElement) return {false, 0, nullptr};
    if (error == Decoder::kUnimplemented) {
        return {false, error_codes::ERROR_CALL_NOT_IMPLEMENTED, decoder.unimplemented()};
    }
    if (error != 0) return {false, error, nullptr};
    return {true, decoder.last_error(), nullptr};
}

} // namespace vitreo::winapi::crypt32
