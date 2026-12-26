#pragma once
/// @file dns_records.hpp
/// @brief Guest DNS_RECORD lists (windnsdef.h DNS_RECORDA/W) built from parsed
///        records, for both bitnesses and the three DNS character sets.
///
/// Layout (net_staples_probe "dns layout"): pNext, pName, wType,
/// wDataLength, Flags, dwTtl, dwReserved, Data at 24 (x86) / 32 (x64).
/// wDataLength (probe "extract" lines): the size of the type's DNS_*_DATA
/// structure plus the names it points at (TXT-like string arrays excluded),
/// or the raw byte count. dwReserved is the record's class (the OPT record's
/// UDP payload size). Flags: Section in bits 0-1, CharSet in bits 3-4.

#include "dns_wire.hpp"

#include <functional>
#include <utility>
#include <vector>

namespace vitreo::winapi::dnsrec {

/// DNS_CHARSET (windns.h).
enum class CharSet : u32 { Unicode = 1, Utf8 = 2, Ansi = 3 };

/// A list image in host memory; pointer members are fixups to resolve
/// against the guest block it is copied to.
struct ListImage {
    std::vector<u8> bytes;
    std::vector<std::pair<usize, usize>> fixups;   ///< (pointer slot, target offset)
    usize count = 0;
};

/// Flags bits other than Section and CharSet, per record (index in list).
using ExtraFlags = std::function<u32(const dnswire::Record&, usize index)>;

/// The flag bit extraction sets on every record and DnsQuery on the first
/// record of each RRset (probe extract: 0x2009; qa example.com: 0x2019 then
/// 0x0019).
inline constexpr u32 kFlagRrsetStart = 0x2000;
/// DnsQuery sets it on records of a type other than A and AAAA (probe qa:
/// MX, SOA, NS, TXT, SRV, PTR flags 0x3019 / 0x1019).
inline constexpr u32 kFlagNonAddress = 0x1000;
/// Records of a type windns.h does not describe (probe extract type=99).
inline constexpr u32 kFlagUnknownType = 0x10000;

[[nodiscard]] ListImage build_list(const std::vector<dnswire::Record>& records, bool is64,
                                   CharSet charset, const ExtraFlags& extra);

/// The image with every pointer resolved for a copy at @p base.
[[nodiscard]] std::vector<u8> resolve(const ListImage& image, u64 base, bool is64);

/// UTF-16 text of a UTF-8 string (invalid bytes become U+FFFD).
[[nodiscard]] std::u16string utf8_to_utf16(const std::string& text);
/// UTF-8 text of UTF-16 units (unpaired surrogates become U+FFFD).
[[nodiscard]] std::string utf16_to_utf8(const std::u16string& text);

}  // namespace vitreo::winapi::dnsrec
