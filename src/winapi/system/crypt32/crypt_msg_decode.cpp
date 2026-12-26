// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_msg_decode.cpp
/// @brief CryptMsgOpenToDecode and CryptMsgUpdate: data and signed messages,
/// whole, detached or streamed.
///
/// Contract: Learn wincrypt!CryptMsgOpenToDecode, CryptMsgUpdate and
/// CMSG_STREAM_INFO; everything Learn leaves open was measured on Windows 11
/// by tools/oracle_probe/wine_staples_crypt_probe.c (msg_* rows,
/// tests/oracle_data/wine_staples_crypt_probe{32,64}.expected, x86 = x64).
/// The decoded message is the same HCRYPTMSG model CryptQueryObject hands
/// out, so CryptMsgGetParam, CryptMsgControl, CryptMsgGetAndVerifySigner and
/// CryptMsgClose serve both.

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/advapi32/security/crypto_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <optional>
#include <span>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr u32 kCmsgData = 1, kCmsgSigned = 2, kCmsgEnveloped = 3, kCmsgSignedAndEnveloped = 4,
              kCmsgHashed = 5, kCmsgEncrypted = 6;
constexpr u32 kCmsgDetachedFlag = 0x4;
constexpr u32 kCmsgCryptReleaseContextFlag = 0x8000;
constexpr u32 kPkcs7Encoding = 0x00010000u;
constexpr u32 kCryptEMsgError = 0x80091001u;
constexpr u32 kCryptEInvalidMsgType = 0x80091004u;
constexpr u32 kStatusAccessViolation = 0xC0000005u;

constexpr std::string_view kOidData = "1.2.840.113549.1.7.1";
constexpr std::string_view kOidSigned = "1.2.840.113549.1.7.2";

/// One DER header at `at`: nullopt while the bytes are not all there yet.
struct Header {
    u8 tag{0};
    usize header{0};
    usize length{0};
    [[nodiscard]] usize end(usize at) const { return at + header + length; }
};
enum class Read { Ok, More, Bad };
[[nodiscard]] Read read_header(std::span<const u8> in, usize at, Header& h) {
    if (at + 2 > in.size()) return Read::More;
    h.tag = in[at];
    const u8 first = in[at + 1];
    if ((first & 0x80) == 0) {
        h.header = 2;
        h.length = first;
        return Read::Ok;
    }
    const usize n = first & 0x7F;
    if (n == 0 || n > 4) return Read::Bad;  // BER indefinite lengths are not read
    if (at + 2 + n > in.size()) return Read::More;
    h.length = 0;
    for (usize i = 0; i < n; ++i) h.length = (h.length << 8) | in[at + 2 + i];
    h.header = 2 + n;
    return Read::Ok;
}

/// The whole TLV at `at` is present.
[[nodiscard]] Read whole(std::span<const u8> in, usize at, Header& h) {
    const Read r = read_header(in, at, h);
    if (r != Read::Ok) return r;
    return h.end(at) <= in.size() ? Read::Ok : Read::More;
}

[[nodiscard]] std::string oid_at(std::span<const u8> in, usize at, const Header& h) {
    return x509::oid_to_string(in.subspan(at + h.header, h.length));
}

/// The ASN.1 error a complete-but-wrong input reports (measured: an empty
/// or truncated message CRYPT_E_ASN1_EOD, a first element that is not the
/// expected one CRYPT_E_ASN1_BADTAG).
[[nodiscard]] u32 tlv_error(std::span<const u8> in, usize at, u8 tag, Header& h) {
    const Read r = whole(in, at, h);
    if (r == Read::More) return x509::kCryptEAsn1Eod;
    if (r == Read::Bad) return x509::kCryptEAsn1Corrupt;
    if (h.tag != tag) return x509::kCryptEAsn1BadTag;
    return 0;
}

/// Where a streamed message's inner content sits, as far as the input
/// already reaches.
struct ContentLocation {
    bool known{false};           ///< the content's header has been read
    usize header_at{0};          ///< a SEQUENCE eContent's own header ...
    usize header_size{0};        ///< ... delivered as one chunk first
    usize start{0};              ///< content bytes [start, start + length)
    usize length{0};
    bool none{false};            ///< a detached SignedData: no eContent
};

/// Find the content of a ContentInfo(data / signedData) or, for `bare_signed`,
/// of a bare SignedData. Read::More until the headers before it are in.
[[nodiscard]] Read locate_content(std::span<const u8> in, bool bare_signed, ContentLocation& out) {
    Header h;
    usize at = 0;
    bool data = false;
    if (!bare_signed) {
        if (Read r = read_header(in, at, h); r != Read::Ok) return r;
        if (h.tag != 0x30) return Read::Bad;
        at += h.header;
        if (Read r = whole(in, at, h); r != Read::Ok) return r;
        if (h.tag != 0x06) return Read::Bad;
        const std::string type = oid_at(in, at, h);
        if (type != kOidData && type != kOidSigned) return Read::Bad;
        data = type == kOidData;
        at = h.end(at);
        if (Read r = read_header(in, at, h); r != Read::Ok) return r;
        if (h.tag != 0xA0) return Read::Bad;
        at += h.header;
    }
    if (data) {
        if (Read r = read_header(in, at, h); r != Read::Ok) return r;
        if (h.tag != 0x04) return Read::Bad;
        out.known = true;
        out.start = at + h.header;
        out.length = h.length;
        return Read::Ok;
    }
    // SignedData { version, digestAlgorithms, encapContentInfo, ... }
    if (Read r = read_header(in, at, h); r != Read::Ok) return r;
    if (h.tag != 0x30) return Read::Bad;
    at += h.header;
    for (u8 tag : {u8{0x02}, u8{0x31}}) {
        if (Read r = whole(in, at, h); r != Read::Ok) return r;
        if (h.tag != tag) return Read::Bad;
        at = h.end(at);
    }
    Header encap;
    if (Read r = read_header(in, at, encap); r != Read::Ok) return r;
    if (encap.tag != 0x30) return Read::Bad;
    const usize encap_end = encap.end(at);
    at += encap.header;
    if (Read r = whole(in, at, h); r != Read::Ok) return r;
    if (h.tag != 0x06) return Read::Bad;
    at = h.end(at);
    if (at >= encap_end) {
        out.known = true;
        out.none = true;
        return Read::Ok;
    }
    if (Read r = read_header(in, at, h); r != Read::Ok) return r;
    if (h.tag != 0xA0) return Read::Bad;
    at += h.header;
    if (Read r = read_header(in, at, h); r != Read::Ok) return r;
    out.known = true;
    if (h.tag == 0x04) {
        out.start = at + h.header;
    } else {
        out.header_at = at;
        out.header_size = h.header;
        out.start = at + h.header;
    }
    out.length = h.length;
    return Read::Ok;
}

} // namespace

u32 Crypt32Manager::decode_message(std::span<const u8> in, u32 open_type, QueryMessage& q,
                                   bool require_signer) {
    Header h;
    auto signed_from = [&](std::span<const u8> content_info) -> u32 {
        auto parsed = authenticode::parse_signed_data(content_info, require_signer);
        if (parsed.is_err()) return x509::kCryptEAsn1Corrupt;
        auto& sd = parsed.value();
        q.type = kCmsgSigned;
        q.content_type = sd.content_type;
        q.content = std::move(sd.content);
        q.content_value = std::move(sd.content_value);
        q.certificates = std::move(sd.certificates);
        q.crls = std::move(sd.crls);
        q.signers = std::move(sd.signers);
        return 0;
    };
    auto unimplemented = [](const char* what) {
        crypt32::report_unimplemented("crypt32!CryptMsgUpdate", what);
        return error_codes::ERROR_CALL_NOT_IMPLEMENTED;
    };
    switch (open_type) {
    case 0: {
        if (const u32 e = tlv_error(in, 0, 0x30, h)) return e;
        usize at = h.header;
        Header oid;
        if (const u32 e = tlv_error(in, at, 0x06, oid)) return e;
        const std::string type = oid_at(in, at, oid);
        if (type == kOidSigned) return signed_from(in.subspan(0, h.end(0)));
        if (type == kOidData) {
            at = oid.end(at);
            Header wrapper, octets;
            if (const u32 e = tlv_error(in, at, 0xA0, wrapper)) return e;
            if (const u32 e = tlv_error(in, at + wrapper.header, 0x04, octets)) return e;
            const auto value = in.subspan(at + wrapper.header + octets.header, octets.length);
            q.type = kCmsgData;
            q.content_value.assign(value.begin(), value.end());
            return 0;
        }
        if (type == "1.2.840.113549.1.7.3" || type == "1.2.840.113549.1.7.4" ||
            type == "1.2.840.113549.1.7.5" || type == "1.2.840.113549.1.7.6") {
            return unimplemented("enveloped, hashed and encrypted messages");
        }
        return kCryptEInvalidMsgType;
    }
    case kCmsgData: {
        if (const u32 e = tlv_error(in, 0, 0x04, h)) return e;
        const auto value = in.subspan(h.header, h.length);
        q.type = kCmsgData;
        q.content_value.assign(value.begin(), value.end());
        return 0;
    }
    case kCmsgSigned: {
        // A bare SignedData: its first element is the version INTEGER
        // (measured: a whole ContentInfo here is CRYPT_E_ASN1_BADTAG).
        if (const u32 e = tlv_error(in, 0, 0x30, h)) return e;
        Header version;
        if (const u32 e = tlv_error(in, h.header, 0x02, version)) return e;
        // Rewrap it as ContentInfo(signedData) for the shared parser.
        const std::vector<u8> oid{0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x02};
        auto wrap = [](u8 tag, const std::vector<u8>& value) {
            std::vector<u8> out{tag};
            const usize n = value.size();
            if (n < 0x80) out.push_back(static_cast<u8>(n));
            else if (n < 0x100) { out.push_back(0x81); out.push_back(static_cast<u8>(n)); }
            else if (n < 0x10000) { out.push_back(0x82); out.push_back(static_cast<u8>(n >> 8)); out.push_back(static_cast<u8>(n)); }
            else { out.push_back(0x83); out.push_back(static_cast<u8>(n >> 16)); out.push_back(static_cast<u8>(n >> 8)); out.push_back(static_cast<u8>(n)); }
            out.insert(out.end(), value.begin(), value.end());
            return out;
        };
        std::vector<u8> body = oid;
        const auto bare = in.subspan(0, h.end(0));
        const auto inner = wrap(0xA0, std::vector<u8>(bare.begin(), bare.end()));
        body.insert(body.end(), inner.begin(), inner.end());
        const auto content_info = wrap(0x30, body);
        return signed_from(content_info);
    }
    case kCmsgEnveloped: case kCmsgSignedAndEnveloped: case kCmsgHashed: case kCmsgEncrypted:
        return unimplemented("enveloped, hashed and encrypted messages");
    default:
        return kCryptEInvalidMsgType;
    }
}

// HCRYPTMSG CryptMsgOpenToDecode(DWORD dwMsgEncodingType, DWORD dwFlags,
//     DWORD dwMsgType, HCRYPTPROV_LEGACY hCryptProv, PCERT_INFO
//     pRecipientInfo, PCMSG_STREAM_INFO pStreamInfo) -- stdcall 24.
// Measured: an encoding without PKCS_7_ASN_ENCODING, or a non-NULL
// pRecipientInfo (reserved), is E_INVALIDARG; every dwMsgType value opens
// (the type is checked by CryptMsgUpdate); undefined flags are accepted;
// success leaves the last error, except the first in a process.
u32 Crypt32Manager::crypt_msg_open_to_decode(Marshaler& m) {
    const u32 encoding = m.arg32(0);
    const u32 flags = m.arg32(1);
    const u32 type = m.arg32(2);
    const u64 provider = m.arg(3);
    const GuestAddr recipient = m.arg_ptr(4);
    const GuestAddr stream = m.arg_ptr(5);
    if ((encoding & kPkcs7Encoding) == 0 || recipient != 0) {
        set_last_error(crypt32::err::kEInvalidArg);
        return 0;
    }
    QueryMessage q;
    q.decoder = true;
    q.type = 0;
    q.open_type = type;
    q.open_flags = flags;
    if ((flags & kCmsgCryptReleaseContextFlag) != 0) q.release_provider = static_cast<u32>(provider);
    if (stream != 0) {
        // CMSG_STREAM_INFO {DWORD cbContent; PFN_CMSG_STREAM_OUTPUT
        // pfnStreamOutput; void* pvArg}. cbContent only matters to an encode.
        const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
        q.streaming = true;
        q.stream_output = m.read_ptr(stream + ps).value_or(0);
        q.stream_arg = m.read_ptr(stream + 2 * ps).value_or(0);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    const u32 handle = m_next_message_handle++;
    m_query_messages.emplace(handle, std::move(q));
    // The process's first open clears the last error, later ones leave it
    // (measured: msg_open 0, every later msg_*_open 0xdead) -- as the first
    // CryptHashCertificate2 does.
    std::call_once(m_msg_open_once, [] { set_last_error(0); });
    return handle;
}

bool Crypt32Manager::stream_available(Marshaler& m, QueryMessage& q, bool final_update) {
    // PFN_CMSG_STREAM_OUTPUT(const void* pvArg, BYTE* pbData, DWORD cbData,
    // BOOL fFinal). A NULL callback faults inside CryptMsgUpdate, which
    // reports the exception code (measured: last error 0xC0000005).
    auto deliver = [&](std::span<const u8> bytes, bool final) -> bool {
        if (q.stream_output == 0) {
            set_last_error(kStatusAccessViolation);
            return false;
        }
        if (!m_guest_caller) {
            crypt32::report_unimplemented("crypt32!CryptMsgUpdate", "streaming without a guest caller");
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            return false;
        }
        const GuestAddr buffer = alloc_guest(static_cast<u32>(std::max<usize>(bytes.size(), 1)));
        if (buffer == 0) {
            set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
            return false;
        }
        if (!bytes.empty()) (void)m.memory().write_bytes(buffer, bytes.data(), bytes.size());
        const u64 args[4] = {q.stream_arg, buffer, static_cast<u64>(bytes.size()), final ? 1u : 0u};
        const u64 ok = m_guest_caller(static_cast<GuestAddr>(q.stream_output), args, 4);
        free_guest(buffer);
        // A FALSE from the callback fails the update with the callback's
        // own last error (Learn: SetLastError is not called after it).
        return static_cast<u32>(ok) != 0;
    };
    const std::span<const u8> in(q.input);
    if (q.open_type == kCmsgData) {
        // A typed data stream hands the input through as it comes, the
        // final update's chunk marked final (measured: msg_stream_data_bare,
        // one 6-byte call with fFinal).
        const std::span<const u8> fresh = in.subspan(q.stream_delivered);
        q.stream_delivered = in.size();
        return deliver(fresh, final_update);
    }
    if (q.stream_final_sent) return true;
    ContentLocation where;
    const Read r = locate_content(in, q.open_type == kCmsgSigned, where);
    if (r != Read::Ok || !where.known) return true;   // headers not complete yet (or bad: see final)
    if (where.none) {
        q.stream_final_sent = true;
        return deliver({}, true);
    }
    // Measured: a SEQUENCE eContent arrives as its header, then its body;
    // an OCTET STRING's contents as they arrive; then an empty final call
    // once the content ends.
    if (where.header_size != 0 && !q.stream_header_sent) {
        q.stream_header_sent = true;
        if (!deliver(in.subspan(where.header_at, where.header_size), false)) return false;
    }
    const usize available = std::min(in.size(), where.start + where.length);
    if (available > where.start + q.stream_delivered) {
        const auto chunk = in.subspan(where.start + q.stream_delivered,
                                      available - where.start - q.stream_delivered);
        q.stream_delivered += chunk.size();
        if (!deliver(chunk, false)) return false;
    }
    if (q.stream_delivered == where.length) {
        q.stream_final_sent = true;
        if (!deliver({}, true)) return false;
    }
    return true;
}

// BOOL CryptMsgUpdate(HCRYPTMSG, const BYTE* pbData, DWORD cbData, BOOL
//     fFinal) -- stdcall 16, for a message from CryptMsgOpenToDecode.
// Measured:
//  - without streaming, the message is one fFinal update: a non-final
//    update is CRYPT_E_MSG_ERROR (and its bytes are dropped), as is any
//    update after the final one -- except, for CMSG_DETACHED_FLAG, the
//    detached content updates that follow, the last with fFinal;
//  - a ContentInfo of an unknown type is CRYPT_E_INVALID_MSG_TYPE; a
//    truncated or empty one CRYPT_E_ASN1_EOD; one that is not a SEQUENCE
//    (or, with dwMsgType CMSG_DATA / CMSG_SIGNED, input that is not the bare
//    OCTET STRING / SignedData) CRYPT_E_ASN1_BADTAG;
//  - streaming hands the content to pfnStreamOutput as it arrives (see
//    stream_available) and decodes the rest at fFinal; a signed message
//    whose content is not an OCTET STRING still ends in CRYPT_E_MSG_ERROR
//    after the whole content was delivered and the message decoded;
//  - success sets the last error to 0.
u32 Crypt32Manager::crypt_msg_update(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    const GuestAddr data = m.arg_ptr(1);
    const u32 size = m.arg32(2);
    const bool final_update = m.arg32(3) != 0;
    std::vector<u8> bytes(size);
    if (size != 0 && (data == 0 || m.memory().read_bytes(data, bytes.data(), size).is_err())) {
        set_last_error(crypt32::err::kEInvalidArg);
        return 0;
    }
    QueryMessage q;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_query_messages.find(handle);
        if (it == m_query_messages.end()) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            return 0;
        }
        q = it->second;
    }
    auto store = [&] {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_query_messages.find(handle);
        if (it != m_query_messages.end()) it->second = q;
    };
    auto fail = [&](u32 error) {
        store();
        set_last_error(error);
        return 0u;
    };
    if (!q.decoder) return fail(kCryptEMsgError);
    if (q.decoded) {
        const bool detached = (q.open_flags & kCmsgDetachedFlag) != 0;
        if (!detached || q.detached_done) return fail(kCryptEMsgError);
        // The detached content is what the signers digested.
        if (q.type == kCmsgSigned) {
            if (q.input.empty()) q.content_value.clear();
            q.input.insert(q.input.end(), bytes.begin(), bytes.end());
            if (final_update) {
                q.content_value = q.input;
                q.detached_done = true;
            }
        } else if (final_update) {
            q.detached_done = true;
        }
        store();
        set_last_error(0);
        return 1;
    }
    if (!q.streaming) {
        if (!final_update) return fail(kCryptEMsgError);
        if (const u32 e = decode_message(bytes, q.open_type, q, false)) return fail(e);
    } else {
        q.input.insert(q.input.end(), bytes.begin(), bytes.end());
        store();
        if (!stream_available(m, q, final_update)) {
            const u32 error = get_last_error();
            return fail(error);
        }
        if (!final_update) {
            store();
            set_last_error(0);
            return 1;
        }
        if (const u32 e = decode_message(q.input, q.open_type, q, false)) return fail(e);
    }
    q.decoded = true;
    q.input.clear();
    if (q.release_provider != 0) {
        (void)capi::release_provider(q.release_provider);
        q.release_provider = 0;
    }
    // Streamed signed content that is not an OCTET STRING (measured with
    // SpcIndirectDataContent).
    const bool stream_error = q.streaming && q.type == kCmsgSigned && !q.content.empty() &&
                              q.content.front() != 0x04;
    if (stream_error) return fail(kCryptEMsgError);
    store();
    set_last_error(0);
    return 1;
}

} // namespace vitreo::winapi::crypt32
