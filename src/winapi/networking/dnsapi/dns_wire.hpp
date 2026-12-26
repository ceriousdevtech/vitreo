#pragma once
/// @file dns_wire.hpp
/// @brief DNS wire-format codec behind dnsapi.dll: the question message
///        DnsWriteQuestionToBuffer builds and the response parser that
///        DnsExtractRecordsFromMessage and DnsQuery share.
///
/// Every rule here is measured by tools/oracle_probe/net_staples_probe
/// (tests/oracle_data/net_staples_probe{32,64}.expected, "wq" and "extract"
/// lines); the record layouts they feed are windnsdef.h's (same probe,
/// "dns layout").

#include <vitreo/common.hpp>

#include <array>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::dnswire {

// DNS_STATUS values (winerror.h).
inline constexpr u32 kErrorInvalidData = 13;
inline constexpr u32 kErrorInvalidParameter = 87;
inline constexpr u32 kErrorInvalidName = 123;
inline constexpr u32 kDnsErrorRcodeBase = 9000;     ///< DNS_ERROR_RCODE_* = 9000 + RCODE
inline constexpr u32 kDnsInfoNoRecords = 9501;
inline constexpr u32 kDnsErrorBadPacket = 9502;

// Record types with a structured DNS_RECORD data member (windns.h).
inline constexpr u16 kTypeA = 1, kTypeNs = 2, kTypeMd = 3, kTypeMf = 4, kTypeCname = 5,
                     kTypeSoa = 6, kTypeMb = 7, kTypeMg = 8, kTypeMr = 9, kTypeNull = 10,
                     kTypeWks = 11, kTypePtr = 12, kTypeHinfo = 13, kTypeMinfo = 14,
                     kTypeMx = 15, kTypeText = 16, kTypeRp = 17, kTypeAfsdb = 18,
                     kTypeX25 = 19, kTypeIsdn = 20, kTypeRt = 21, kTypeSig = 24,
                     kTypeKey = 25, kTypeAaaa = 28, kTypeNxt = 30, kTypeSrv = 33,
                     kTypeAtma = 34, kTypeNaptr = 35, kTypeDname = 39, kTypeOpt = 41,
                     kTypeDs = 43, kTypeRrsig = 46, kTypeNsec = 47, kTypeDnskey = 48,
                     kTypeTlsa = 52, kTypeSvcb = 64, kTypeHttps = 65, kTypeTkey = 249,
                     kTypeTsig = 250;

/// DNS_SECTION (windns.h).
enum class Section : u8 { Question = 0, Answer = 1, Authority = 2, Additional = 3 };

/// How the DNS_RECORD data member of a record is laid out.
enum class Shape : u8 {
    Address4,     ///< DNS_A_DATA
    Address6,     ///< DNS_AAAA_DATA
    OneName,      ///< DNS_PTR_DATA (NS, MD, MF, CNAME, MB, MG, MR, PTR, DNAME)
    TwoNames,     ///< DNS_MINFO_DATA (MINFO, RP)
    Preference,   ///< DNS_MX_DATA (MX, AFSDB, RT)
    Soa,          ///< DNS_SOA_DATA
    Strings,      ///< DNS_TXT_DATA (TXT, HINFO, ISDN, X25)
    Srv,          ///< DNS_SRV_DATA
    Key,          ///< DNS_KEY_DATA / DNS_DS_DATA (4 header bytes + blob)
    Tlsa,         ///< DNS_TLSA_DATA
    Sig,          ///< DNS_SIG_DATA (SIG, RRSIG)
    Nsec,         ///< DNS_NSEC_DATA
    Naptr,        ///< DNS_NAPTR_DATA
    Wks,          ///< DNS_WKS_DATA
    Opt,          ///< DNS_OPT_DATA
    Raw,          ///< bytes as received (ATMA, and unknown types)
};

/// One resource record as parsed. Names are UTF-8 without the trailing dot
/// (the root is "."); character strings keep their bytes.
struct Record {
    std::string name;
    u16 type = 0;
    u16 klass = 0;
    u32 ttl = 0;
    Section section = Section::Answer;
    Shape shape = Shape::Raw;
    bool unknown_type = false;          ///< Flags bit 0x10000 (probe extract type=99)
    std::array<u8, 16> address{};       ///< Address4 (bytes 0..3) / Address6
    std::vector<std::string> names;     ///< in DNS_*_DATA member order
    std::vector<std::string> strings;   ///< Strings / Naptr flags, service, regexp
    std::array<u32, 5> numbers{};       ///< fixed numeric members, in order
    std::vector<u8> blob;               ///< Key / Tlsa / Sig / Nsec / Wks / Opt / Raw bytes
};

/// The outcome of DnsExtractRecordsFromMessage's parse.
struct ParseResult {
    u32 status = 0;
    std::vector<Record> records;   ///< valid even when status != 0 (BAD_PACKET keeps earlier sections)
};

/// Parse @p message. @p counts_in_host_order: the header counts were flipped
/// to host order (DNS_BYTE_FLIP_HEADER_COUNTS), as DnsExtractRecordsFromMessage
/// requires; a message straight off the wire passes false.
[[nodiscard]] ParseResult parse_message(std::span<const u8> message, bool counts_in_host_order);

/// The RCODE and the ID of a message whose header is in network order.
[[nodiscard]] u16 message_rcode(std::span<const u8> message) noexcept;

/// Build DnsWriteQuestionToBuffer's query message into @p out (network byte
/// order). Returns false for a name the wire cannot carry (an empty label
/// inside it, a label over 63 bytes, more than 255 bytes); @p out then holds
/// what Windows has written by that point (the zeroed header and the labels
/// before the bad one; @p unwritten_at, when not npos, is a byte of @p out
/// Windows leaves untouched). @p empty_name is set for the empty name, which
/// encodes as the root but leaves ERROR_INVALID_PARAMETER as the last error.
[[nodiscard]] bool encode_question(const std::string& utf8_name, u16 type, u16 xid,
                                   bool recursion_desired, std::vector<u8>& out,
                                   bool& empty_name, usize& unwritten_at);

/// The smallest *pdwBufferSize DnsWriteQuestionToBuffer accepts (probe: it
/// fails below 1472 bytes and reports 1472).
inline constexpr u32 kQuestionBufferMinimum = 1472;

}  // namespace vitreo::winapi::dnswire
