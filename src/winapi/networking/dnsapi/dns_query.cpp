/// @file dns_query.cpp
/// @brief DnsQuery_A/W/UTF8, DnsQueryEx, DnsCancelQuery,
///        DnsWriteQuestionToBuffer_W/UTF8 and DnsExtractRecordsFromMessage_W/UTF8.
///
/// Contract: Learn (windns.h) plus tools/oracle_probe/net_staples_probe
/// (tests/oracle_data/net_staples_probe{32,64}.expected):
///
/// DnsQuery (qa/qw lines):
///   - NULL pszName: ERROR_INVALID_PARAMETER. A name the wire cannot carry
///     ("a..b"): ERROR_INVALID_NAME. The empty name queries the computer's
///     DNS host name.
///   - An IPv4 / IPv6 literal queried for A / AAAA answers itself, "localhost"
///     answers 127.0.0.1 / ::1 and the computer's host name its own
///     addresses, all without a wire query: Section 0 (question), TTL 1200,
///     every record flagged 0x2000. A literal leaves the last error alone;
///     the other answers clear it.
///   - The hosts file (%SystemRoot%\System32\drivers\etc\hosts) answers unless
///     DNS_QUERY_NO_HOSTS_FILE; then the per-process cache unless
///     DNS_QUERY_BYPASS_CACHE / DNS_QUERY_WIRE_ONLY; DNS_QUERY_NO_WIRE_QUERY
///     stops there.
///   - Wire answers come from the host resolver configuration (or pExtra's
///     IP4_ARRAY / DnsQueryEx's DNS_ADDR_ARRAY servers): the answer section
///     (CNAME records first) and the additional section, Section 1 / 3, the
///     first record of each RRset flagged 0x2000 and records of types other
///     than A / AAAA flagged 0x1000. No answer is DNS_INFO_NO_RECORDS, an
///     error RCODE DNS_ERROR_RCODE_*, no reply ERROR_TIMEOUT.
///   - DNS_QUERY_DUAL_ADDR on an AAAA query adds the A records as
///     IPv4-mapped AAAA records.
///   - ppQueryResults may be NULL; a non-NULL pReserved receives NULL.
///   - Records: DnsQuery_W Unicode (CharSet 1), DnsQuery_UTF8 UTF-8 (2),
///     DnsQuery_A ANSI (3). Free with DnsRecordListFree.
///
/// DnsQueryEx (qex lines):
///   - NULL pQueryRequest / pQueryResults, a request Version other than 1-3,
///     a result Version other than 1, or a NULL QueryName:
///     ERROR_INVALID_PARAMETER.
///   - Synchronous (no completion routine): the status is returned and stored
///     in QueryStatus; QueryOptions echoes the request; pQueryRecords holds
///     the records.
///   - With a completion routine an answer known locally (literal,
///     localhost, own host name, hosts file, cache) still completes
///     synchronously without calling it; otherwise DNS_REQUEST_PENDING, the
///     cancel handle is filled in, and the routine later runs on another
///     thread with (pQueryContext, pQueryResults) after the results are
///     stored.
///   - DnsCancelQuery on a pending query calls the routine on the cancelling
///     thread with QueryStatus ERROR_CANCELLED and returns 0 (again: 0); a
///     handle no query filled in is ERROR_INVALID_PARAMETER.
///
/// DnsWriteQuestionToBuffer (wq lines): see dns_wire.hpp; a *pdwBufferSize
/// below 1472 is FALSE with 1472 stored and nothing written.
///
/// DnsExtractRecordsFromMessage (extract lines): see dns_wire.cpp. The W form
/// leaves ERROR_INVALID_PARAMETER as the last error once it has built a
/// record; *ppRecord is NULL when no record is reported and untouched on
/// ERROR_INVALID_PARAMETER.

#include "dnsapi.hpp"
#include "dns_records.hpp"
#include "dns_wire.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/networking/net_recorder.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <resolv.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>

namespace vitreo::winapi::inline dnsapi {

namespace {

using dnswire::Record;
using dnswire::Section;
using dnsrec::CharSet;

constexpr u32 ERROR_INVALID_PARAMETER = 87;
constexpr u32 ERROR_NOT_ENOUGH_MEMORY = 8;
constexpr u32 ERROR_NOT_SUPPORTED = 50;
constexpr u32 ERROR_TIMEOUT = 1460;
constexpr u32 ERROR_CANCELLED = 1223;
constexpr u32 DNS_REQUEST_PENDING = 9506;

// DNS_QUERY_* options (windns.h).
constexpr u64 DNS_QUERY_ACCEPT_TRUNCATED_RESPONSE = 0x1;
constexpr u64 DNS_QUERY_USE_TCP_ONLY = 0x2;
constexpr u64 DNS_QUERY_NO_RECURSION = 0x4;
constexpr u64 DNS_QUERY_BYPASS_CACHE = 0x8;
constexpr u64 DNS_QUERY_NO_WIRE_QUERY = 0x10;
constexpr u64 DNS_QUERY_NO_HOSTS_FILE = 0x40;
constexpr u64 DNS_QUERY_WIRE_ONLY = 0x100;
constexpr u64 DNS_QUERY_DUAL_ADDR = 0x4000;

constexpr u32 kLocalTtl = 1200;          // probe qw localhost ttl
constexpr usize kCancelHandleSize = 32;  // sizeof(DNS_QUERY_CANCEL)
constexpr u32 kCancelMagic = 0x51584E44; // "DNXQ"

bool iequal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

std::string without_trailing_dot(std::string name) {
    if (name.size() > 1 && name.back() == '.') name.pop_back();
    return name;
}

Record address_record(const std::string& name, u16 type, const u8* bytes, Section section, u32 ttl) {
    Record r;
    r.name = name;
    r.type = type;
    r.klass = 1;
    r.ttl = ttl;
    r.section = section;
    r.shape = type == dnswire::kTypeA ? dnswire::Shape::Address4 : dnswire::Shape::Address6;
    std::memcpy(r.address.data(), bytes, type == dnswire::kTypeA ? 4 : 16);
    return r;
}

/// The host's own addresses of one family (non-loopback, IPv6 link-local
/// excluded), for a query of the computer's host name.
std::vector<std::array<u8, 16>> own_addresses(bool v6) {
    std::vector<std::array<u8, 16>> out;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return out;
    for (ifaddrs* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || (it->ifa_flags & IFF_LOOPBACK) || !(it->ifa_flags & IFF_UP)) continue;
        std::array<u8, 16> a{};
        if (!v6 && it->ifa_addr->sa_family == AF_INET) {
            std::memcpy(a.data(), &reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr, 4);
        } else if (v6 && it->ifa_addr->sa_family == AF_INET6) {
            const auto* in6 = reinterpret_cast<const sockaddr_in6*>(it->ifa_addr);
            if (IN6_IS_ADDR_LINKLOCAL(&in6->sin6_addr)) continue;
            std::memcpy(a.data(), &in6->sin6_addr, 16);
        } else {
            continue;
        }
        if (std::find(out.begin(), out.end(), a) == out.end()) out.push_back(a);
    }
    ::freeifaddrs(list);
    return out;
}

/// hosts-file lines "address name [aliases]" matching @p name.
std::vector<Record> hosts_file_answer(const std::string& text, const std::string& name, u16 type) {
    std::vector<Record> out;
    usize pos = 0;
    while (pos < text.size()) {
        usize end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (const usize hash = line.find('#'); hash != std::string::npos) line.resize(hash);
        std::vector<std::string> fields;
        usize i = 0;
        while (i < line.size()) {
            while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
            usize j = i;
            while (j < line.size() && !std::isspace(static_cast<unsigned char>(line[j]))) ++j;
            if (j > i) fields.push_back(line.substr(i, j - i));
            i = j;
        }
        if (fields.size() < 2) continue;
        u8 bytes[16]{};
        const bool v4 = ::inet_pton(AF_INET, fields[0].c_str(), bytes) == 1;
        const bool v6 = !v4 && ::inet_pton(AF_INET6, fields[0].c_str(), bytes) == 1;
        if ((type == dnswire::kTypeA && !v4) || (type == dnswire::kTypeAaaa && !v6)) continue;
        for (usize k = 1; k < fields.size(); ++k) {
            if (iequal(without_trailing_dot(fields[k]), name)) {
                out.push_back(address_record(name, type, bytes, Section::Answer, kLocalTtl));
                break;
            }
        }
    }
    return out;
}

struct DnsServer {
    res_sockaddr_union address{};
};

/// Send @p question to the host resolver (or @p servers) and parse the reply.
DnsapiManager::QueryOutcome wire_query(const std::vector<u8>& question, u64 options,
                                       const std::vector<DnsServer>& servers) {
    DnsapiManager::QueryOutcome outcome;
    struct __res_state state;
    std::memset(&state, 0, sizeof(state));
    if (res_ninit(&state) != 0) {
        outcome.status = ERROR_TIMEOUT;
        return outcome;
    }
    if (!servers.empty()) {
        std::vector<res_sockaddr_union> list;
        for (const auto& s : servers) list.push_back(s.address);
        res_setservers(&state, list.data(), static_cast<int>(list.size()));
    }
    if (options & DNS_QUERY_USE_TCP_ONLY) state.options |= RES_USEVC;
    if (options & DNS_QUERY_ACCEPT_TRUNCATED_RESPONSE) state.options |= RES_IGNTC;
    std::vector<u8> answer(65535);
    const int n = res_nsend(&state, question.data(), static_cast<int>(question.size()), answer.data(),
                            static_cast<int>(answer.size()));
    res_ndestroy(&state);
    if (n <= 0) {
        outcome.status = ERROR_TIMEOUT;
        return outcome;
    }
    answer.resize(static_cast<usize>(n));
    auto parsed = dnswire::parse_message(answer, false);
    if (parsed.status == dnswire::kDnsErrorBadPacket && dnswire::message_rcode(answer) == 0 &&
        parsed.records.empty() && answer.size() >= 12 &&
        ((answer[6] | answer[7] | answer[8] | answer[9] | answer[10] | answer[11]) == 0)) {
        outcome.status = dnswire::kDnsInfoNoRecords;   // NOERROR with an empty reply
        return outcome;
    }
    if (parsed.status != 0) {
        outcome.status = parsed.status;
        return outcome;
    }
    bool any_answer = false;
    for (auto& r : parsed.records) {
        if (r.type == dnswire::kTypeOpt || r.section == Section::Authority) continue;
        if (r.section == Section::Answer) any_answer = true;
        outcome.records.push_back(std::move(r));
    }
    if (!any_answer) {
        outcome.records.clear();
        outcome.status = dnswire::kDnsInfoNoRecords;
    }
    return outcome;
}

/// Flags DnsQuery sets beyond Section and CharSet (dns_records.hpp).
u32 query_flags(const std::vector<Record>& list, const Record& r, usize index, bool local) {
    if (local) return dnsrec::kFlagRrsetStart;
    u32 flags = 0;
    if (index == 0 || list[index - 1].type != r.type || !iequal(list[index - 1].name, r.name) ||
        list[index - 1].section != r.section) {
        flags |= dnsrec::kFlagRrsetStart;
    }
    if (r.type != dnswire::kTypeA && r.type != dnswire::kTypeAaaa) flags |= dnsrec::kFlagNonAddress;
    return flags;
}

}  // namespace

// -----------------------------------------------------------------------------
// The resolver
// -----------------------------------------------------------------------------

DnsapiManager::QueryOutcome DnsapiManager::resolve(const std::string& raw_name, u16 type,
                                                   u64 options, const std::vector<std::array<u8, 28>>& server_sockaddrs,
                                                   bool allow_wire) {
    QueryOutcome outcome;
    std::string name = without_trailing_dot(raw_name);
    if (name.empty()) name = m_host_name_provider ? m_host_name_provider() : std::string{};
    std::vector<u8> question;
    bool empty = false;
    usize unwritten = 0;
    if (name.empty() || !dnswire::encode_question(name, type, 0, true, question, empty, unwritten)) {
        outcome.status = dnswire::kErrorInvalidName;
        outcome.local = true;
        return outcome;
    }
    // IP literals answer themselves.
    u8 literal[16]{};
    const bool v4_literal = ::inet_pton(AF_INET, name.c_str(), literal) == 1;
    const bool v6_literal = !v4_literal && ::inet_pton(AF_INET6, name.c_str(), literal) == 1;
    if (v4_literal || v6_literal) {
        outcome.local = true;
        outcome.literal = true;
        if ((type == dnswire::kTypeA && v4_literal) || (type == dnswire::kTypeAaaa && v6_literal)) {
            outcome.records.push_back(address_record(name, type, literal, Section::Question, kLocalTtl));
        } else {
            outcome.status = dnswire::kDnsInfoNoRecords;
        }
        return outcome;
    }
    const bool address_query = type == dnswire::kTypeA || type == dnswire::kTypeAaaa;
    const bool dual = type == dnswire::kTypeAaaa && (options & DNS_QUERY_DUAL_ADDR);
    const auto add_addresses = [&](const std::vector<std::array<u8, 16>>& list, u16 t) {
        for (const auto& a : list) outcome.records.push_back(address_record(name, t, a.data(), Section::Question, kLocalTtl));
    };
    const auto map_v4 = [](const u8* v4) {
        std::array<u8, 16> mapped{};
        mapped[10] = mapped[11] = 0xFF;
        std::memcpy(mapped.data() + 12, v4, 4);
        return mapped;
    };
    // localhost and the computer's own name.
    const std::string host = m_host_name_provider ? m_host_name_provider() : std::string{};
    if (iequal(name, "localhost") || (!host.empty() && iequal(name, host))) {
        outcome.local = true;
        if (!address_query) {
            outcome.status = dnswire::kDnsInfoNoRecords;
            return outcome;
        }
        const bool loop = iequal(name, "localhost");
        if (type == dnswire::kTypeA) {
            if (loop) add_addresses({std::array<u8, 16>{127, 0, 0, 1}}, type);
            else add_addresses(own_addresses(false), type);
        } else {
            if (loop) { std::array<u8, 16> one{}; one[15] = 1; add_addresses({one}, type); }
            else add_addresses(own_addresses(true), type);
            if (dual) {
                std::vector<std::array<u8, 16>> v4 = loop ? std::vector<std::array<u8, 16>>{std::array<u8, 16>{127, 0, 0, 1}}
                                                          : own_addresses(false);
                std::vector<std::array<u8, 16>> mapped;
                for (const auto& a : v4) mapped.push_back(map_v4(a.data()));
                add_addresses(mapped, type);
            }
        }
        if (outcome.records.empty()) outcome.status = dnswire::kDnsInfoNoRecords;
        return outcome;
    }
    // hosts file.
    if (!(options & DNS_QUERY_NO_HOSTS_FILE) && !(options & DNS_QUERY_WIRE_ONLY) && address_query && m_hosts_reader) {
        if (const auto text = m_hosts_reader()) {
            auto found = hosts_file_answer(*text, name, type);
            if (!found.empty()) {
                outcome.local = true;
                outcome.records = std::move(found);
                return outcome;
            }
        }
    }
    // cache.
    std::string key;
    for (char c : name) key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    key += '/' + std::to_string(type) + (dual ? "/dual" : "");
    if (!(options & DNS_QUERY_BYPASS_CACHE) && !(options & DNS_QUERY_WIRE_ONLY)) {
        std::lock_guard lock(m_mu);
        const auto it = m_cache.find(key);
        if (it != m_cache.end()) {
            if (std::chrono::steady_clock::now() < it->second.expires) {
                outcome.local = true;
                outcome.status = it->second.status;
                outcome.records = it->second.records;
                return outcome;
            }
            m_cache.erase(it);
        }
    }
    if (options & DNS_QUERY_NO_WIRE_QUERY) {
        outcome.local = true;
        outcome.status = dnswire::kDnsInfoNoRecords;
        return outcome;
    }
    if (!allow_wire) {
        outcome.status = DNS_REQUEST_PENDING;
        return outcome;
    }
    std::vector<DnsServer> servers;
    for (const auto& sa : server_sockaddrs) {
        DnsServer s;
        u16 family = 0;
        std::memcpy(&family, sa.data(), 2);
        if (family == 2) {
            sockaddr_in in{};
            in.sin_len = sizeof(in);
            in.sin_family = AF_INET;
            std::memcpy(&in.sin_port, sa.data() + 2, 2);
            if (in.sin_port == 0) in.sin_port = htons(53);
            std::memcpy(&in.sin_addr, sa.data() + 4, 4);
            std::memcpy(&s.address.sin, &in, sizeof(in));
        } else {
            sockaddr_in6 in6{};
            in6.sin6_len = sizeof(in6);
            in6.sin6_family = AF_INET6;
            std::memcpy(&in6.sin6_port, sa.data() + 2, 2);
            if (in6.sin6_port == 0) in6.sin6_port = htons(53);
            std::memcpy(&in6.sin6_addr, sa.data() + 8, 16);
            std::memcpy(&in6.sin6_scope_id, sa.data() + 24, 4);
            std::memcpy(&s.address.sin6, &in6, sizeof(in6));
        }
        servers.push_back(s);
    }
    std::mt19937 rng(static_cast<u32>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const u16 xid = static_cast<u16>(rng());
    (void)dnswire::encode_question(name, type, xid, !(options & DNS_QUERY_NO_RECURSION), question, empty, unwritten);
    outcome = wire_query(question, options, servers);
    if (dual && outcome.status == dnswire::kDnsInfoNoRecords) outcome.records.clear();
    if (dual) {
        (void)dnswire::encode_question(name, dnswire::kTypeA, static_cast<u16>(xid + 1), !(options & DNS_QUERY_NO_RECURSION), question, empty, unwritten);
        const auto v4 = wire_query(question, options, servers);
        for (const auto& r : v4.records) {
            if (r.type != dnswire::kTypeA || r.section != Section::Answer) continue;
            Record mapped = r;
            mapped.type = dnswire::kTypeAaaa;
            mapped.shape = dnswire::Shape::Address6;
            mapped.address = map_v4(r.address.data());
            outcome.records.push_back(mapped);
        }
        if (!outcome.records.empty()) outcome.status = 0;
    }
    // Answers are kept for their shortest TTL.
    if (outcome.status == 0 || outcome.status == dnswire::kDnsInfoNoRecords ||
        outcome.status == dnswire::kDnsErrorRcodeBase + 3) {
        u32 ttl = 60;
        if (!outcome.records.empty()) {
            ttl = outcome.records.front().ttl;
            for (const auto& r : outcome.records) ttl = std::min(ttl, r.ttl);
        }
        std::lock_guard lock(m_mu);
        m_cache[key] = CacheEntry{outcome.status, outcome.records,
                                  std::chrono::steady_clock::now() + std::chrono::seconds(ttl)};
    }
    return outcome;
}

GuestAddr DnsapiManager::publish_records(GuestMemory& memory, bool is64,
                                         const std::vector<Record>& records, CharSet charset,
                                         const dnsrec::ExtraFlags& extra) {
    if (records.empty()) return 0;
    const auto image = dnsrec::build_list(records, is64, charset, extra);
    const GuestAddr block = alloc_guest_memory(memory, static_cast<u32>(image.bytes.size()));
    if (block == 0) return 0;
    const auto bytes = dnsrec::resolve(image, block, is64);
    if (memory.write_bytes(block, bytes.data(), bytes.size()).is_err()) {
        free_guest_memory(memory, block);
        return 0;
    }
    return block;
}

// -----------------------------------------------------------------------------
// DnsQuery_A / _W / _UTF8
// -----------------------------------------------------------------------------

void DnsapiManager::dns_query(Marshaler& m, CharSet charset) {
    // DNS_STATUS DnsQuery_*(PCxSTR pszName, WORD wType, DWORD Options,
    //     PVOID pExtra, PDNS_RECORD* ppQueryResults, PVOID* pReserved)
    const GuestAddr name_ptr = m.arg_ptr(0);
    const u16 type = static_cast<u16>(m.arg(1));
    const u32 options = static_cast<u32>(m.arg(2));
    const GuestAddr extra = m.arg_ptr(3);
    const GuestAddr results_ptr = m.arg_ptr(4);
    const GuestAddr reserved_ptr = m.arg_ptr(5);
    if (name_ptr == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    std::string name;
    if (charset == CharSet::Unicode) {
        std::u16string w;
        for (u32 i = 0; i < 1024; ++i) {
            const u16 ch = m.read_u16(name_ptr + i * 2).value_or(0);
            if (ch == 0) break;
            w.push_back(static_cast<char16_t>(ch));
        }
        name = dnsrec::utf16_to_utf8(w);
    } else {
        std::string bytes;
        for (u32 i = 0; i < 1024; ++i) {
            const u8 ch = m.read_u8(name_ptr + i).value_or(0);
            if (ch == 0) break;
            bytes.push_back(static_cast<char>(ch));
        }
        if (charset == CharSet::Utf8) {
            name = bytes;
        } else {
            std::u16string w;   // CP_ACP: ASCII is exact; other bytes are kept as Latin-1
            for (char c : bytes) w.push_back(static_cast<char16_t>(static_cast<u8>(c)));
            name = dnsrec::utf16_to_utf8(w);
        }
    }
    // pExtra: the IP4_ARRAY of servers to ask (AddrCount, AddrArray[]).
    std::vector<std::array<u8, 28>> servers;
    if (extra != 0) {
        const u32 count = m.read_u32(extra).value_or(0);
        for (u32 i = 0; i < count && i < 16; ++i) {
            std::array<u8, 28> sa{};
            const u16 family = 2;
            std::memcpy(sa.data(), &family, 2);
            const u32 address = m.read_u32(extra + 4 + i * 4).value_or(0);
            std::memcpy(sa.data() + 4, &address, 4);
            servers.push_back(sa);
        }
    }
    if (reserved_ptr != 0) (void)m.write_ptr(reserved_ptr, 0);
    if (results_ptr != 0) (void)m.write_ptr(results_ptr, 0);
    const auto outcome = resolve(name, type, options, servers, true);
    if (!outcome.literal) set_last_error(0);
    if (outcome.status != 0) {
        m.set_return(outcome.status);
        return;
    }
    if (results_ptr != 0) {
        const bool local = outcome.local && !outcome.records.empty() &&
                           outcome.records.front().section == Section::Question;
        const GuestAddr list = publish_records(m.memory(), m.cpu_is_64bit(), outcome.records, charset,
            [&](const Record& r, usize i) { return query_flags(outcome.records, r, i, local); });
        if (list == 0) {
            m.set_return(ERROR_NOT_ENOUGH_MEMORY);
            return;
        }
        (void)m.write_ptr(results_ptr, list);
    }
    m.set_return(0);
}

void DnsapiManager::impl_DnsQuery_A(Marshaler& m) { dns_query(m, CharSet::Ansi); }
void DnsapiManager::impl_DnsQuery_W(Marshaler& m) { dns_query(m, CharSet::Unicode); }
void DnsapiManager::impl_DnsQuery_UTF8(Marshaler& m) { dns_query(m, CharSet::Utf8); }

// -----------------------------------------------------------------------------
// DnsQueryEx / DnsCancelQuery
// -----------------------------------------------------------------------------

void DnsapiManager::impl_DnsQueryEx(Marshaler& m) {
    // DNS_STATUS DnsQueryEx(PDNS_QUERY_REQUEST, PDNS_QUERY_RESULT, PDNS_QUERY_CANCEL)
    const GuestAddr request = m.arg_ptr(0);
    const GuestAddr result = m.arg_ptr(1);
    const GuestAddr cancel = m.arg_ptr(2);
    if (request == 0 || result == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    const bool is64 = m.cpu_is_64bit();
    const u32 P = is64 ? 8 : 4;
    auto& mem = m.memory();
    const u32 version = mem.read_u32(request).value_or(0);
    const u32 result_version = mem.read_u32(result).value_or(0);
    if (version < 1 || version > 3 || result_version != 1) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    const auto ptr_at = [&](GuestAddr at) -> GuestAddr {
        return is64 ? mem.read_u64(at).value_or(0) : mem.read_u32(at).value_or(0);
    };
    // DNS_QUERY_REQUEST (net_staples_probe layout): QueryName at P,
    // QueryType at 2P, QueryOptions at 16 / 24, pDnsServerList 24 / 32,
    // InterfaceIndex 28 / 40, completion routine 32 / 48, context 36 / 56.
    const GuestAddr name_ptr = ptr_at(request + P);
    const u16 type = mem.read_u16(request + 2 * P).value_or(0);
    const u64 options = mem.read_u64(request + (is64 ? 24 : 16)).value_or(0);
    const GuestAddr server_list = ptr_at(request + (is64 ? 32 : 24));
    const u32 interface_index = mem.read_u32(request + (is64 ? 40 : 28)).value_or(0);
    const GuestAddr callback = ptr_at(request + (is64 ? 48 : 32));
    const GuestAddr context = ptr_at(request + (is64 ? 56 : 36));
    if (name_ptr == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    if (version == 3) {
        // DNS_QUERY_REQUEST3: IsNetworkQueryRequired, RequiredNetworkIndex,
        // cCustomServers, pCustomServers after pQueryContext.
        const GuestAddr tail = request + (is64 ? 64 : 40);
        const u32 required_network = mem.read_u32(tail + 4).value_or(0);
        const u32 custom_count = mem.read_u32(tail + 8).value_or(0);
        const GuestAddr custom = ptr_at(tail + (is64 ? 16 : 12));
        if (custom_count != 0 && custom == 0) {
            m.set_return(ERROR_INVALID_PARAMETER);
            return;
        }
        if (custom_count != 0 || required_network != 0) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dnsapi!DnsQueryEx: DNS_QUERY_REQUEST3 custom servers / required network\n");
            });
            m.set_return(ERROR_NOT_SUPPORTED);
            return;
        }
    }
    if (interface_index != 0) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dnsapi!DnsQueryEx: queries bound to one interface (InterfaceIndex)\n");
        });
        m.set_return(ERROR_NOT_SUPPORTED);
        return;
    }
    std::u16string w;
    for (u32 i = 0; i < 1024; ++i) {
        const u16 ch = mem.read_u16(name_ptr + i * 2).value_or(0);
        if (ch == 0) break;
        w.push_back(static_cast<char16_t>(ch));
    }
    const std::string name = dnsrec::utf16_to_utf8(w);
    // DNS_ADDR_ARRAY: MaxCount, AddrCount, Tag, Family, WordReserved, Flags,
    // MatchFlag, Reserved1, Reserved2, then DNS_ADDR[] (64 bytes, a SOCKADDR
    // in MaxSa) at 32.
    std::vector<std::array<u8, 28>> servers;
    if (server_list != 0) {
        const u32 count = mem.read_u32(server_list + 4).value_or(0);
        for (u32 i = 0; i < count && i < 16; ++i) {
            std::array<u8, 28> sa{};
            (void)mem.read_bytes(server_list + 32 + i * 64, sa.data(), sa.size());
            u16 family = 0;
            std::memcpy(&family, sa.data(), 2);
            if (family != 2 && family != 23) {
                m.set_return(ERROR_INVALID_PARAMETER);
                return;
            }
            servers.push_back(sa);
        }
    }
    const auto store = [](GuestMemory& memory, GuestAddr res, bool wide, u32 status, u64 opts, GuestAddr records) {
        (void)memory.write_u32(res + 4, status);
        (void)memory.write_u64(res + 8, opts);
        if (wide) (void)memory.write_u64(res + 16, records);
        else (void)memory.write_u32(res + 16, static_cast<u32>(records));
    };
    const bool async = callback != 0;
    auto outcome = resolve(name, type, options, servers, !async);
    if (!async || outcome.status != DNS_REQUEST_PENDING) {
        GuestAddr list = 0;
        if (outcome.status == 0) {
            const bool local = outcome.local && !outcome.records.empty() &&
                               outcome.records.front().section == Section::Question;
            list = publish_records(mem, is64, outcome.records, CharSet::Unicode,
                [&](const Record& r, usize i) { return query_flags(outcome.records, r, i, local); });
            if (list == 0 && !outcome.records.empty()) outcome.status = ERROR_NOT_ENOUGH_MEMORY;
        }
        if (!outcome.literal) set_last_error(0);
        store(mem, result, is64, outcome.status, options, list);
        m.set_return(outcome.status);
        return;
    }
    if (!m_threads) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dnsapi!DnsQueryEx: asynchronous completion without a thread manager\n");
        });
        m.set_return(ERROR_NOT_SUPPORTED);
        return;
    }
    // Asynchronous: the query runs on a worker; the cancel handle names it.
    u64 id = 0;
    auto pending = std::make_shared<PendingQuery>();
    pending->callback = callback;
    pending->context = context;
    pending->result = result;
    pending->is64 = is64;
    pending->options = options;
    {
        std::lock_guard lock(m_mu);
        id = m_next_query++;
        m_pending[id] = pending;
    }
    if (cancel != 0) {
        std::array<u8, kCancelHandleSize> handle{};
        std::memcpy(handle.data(), &kCancelMagic, 4);
        std::memcpy(handle.data() + 8, &id, 8);
        (void)mem.write_bytes(cancel, handle.data(), handle.size());
    }
    (void)mem.write_u64(result + 8, options);
    set_last_error(0);
    GuestMemory* memory = &mem;
    std::thread([this, id, pending, memory, name, type, options, servers, store] {
        const networking::NetStopwatch watch;
        auto done = resolve(name, type, options, servers, true);
        networking::record_result("complete DnsQueryEx", done.status, watch.ms());
        {
            std::lock_guard lock(pending->mutex);
            if (pending->finished) return;   // cancelled
            pending->finished = true;
        }
        GuestAddr list = 0;
        if (done.status == 0) {
            list = publish_records(*memory, pending->is64, done.records, CharSet::Unicode,
                [&](const Record& r, usize i) { return query_flags(done.records, r, i, done.local); });
            if (list == 0 && !done.records.empty()) done.status = ERROR_NOT_ENOUGH_MEMORY;
        }
        store(*memory, pending->result, pending->is64, done.status, pending->options, list);
        {
            std::lock_guard lock(m_mu);
            m_pending.erase(id);
            m_settled.insert(id);
        }
        // The completion routine runs on a system thread (Learn: "within the
        // same process context").
        u32 tid = 0;
        const Handle thread = m_threads->create_thread(0, pending->callback, pending->context, 0,
                                                       &tid, pending->result);
        if (thread != INVALID_HANDLE && thread != 0) {
            if (auto* guest_thread = m_threads->get_thread(tid)) guest_thread->launched = true;
            m_threads->run_async(tid, pending->callback, pending->context, pending->result, 0, 2);
            m_threads->close_thread_handle(thread);
        }
    }).detach();
    m.set_return(DNS_REQUEST_PENDING);
}

void DnsapiManager::impl_DnsCancelQuery(Marshaler& m) {
    // DNS_STATUS DnsCancelQuery(PDNS_QUERY_CANCEL pCancelHandle)
    const GuestAddr cancel = m.arg_ptr(0);
    std::array<u8, kCancelHandleSize> handle{};
    if (cancel == 0 || m.memory().read_bytes(cancel, handle.data(), handle.size()).is_err()) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    u32 magic = 0;
    u64 id = 0;
    std::memcpy(&magic, handle.data(), 4);
    std::memcpy(&id, handle.data() + 8, 8);
    std::shared_ptr<PendingQuery> pending;
    {
        std::lock_guard lock(m_mu);
        if (magic != kCancelMagic) {
            m.set_return(ERROR_INVALID_PARAMETER);
            return;
        }
        const auto it = m_pending.find(id);
        if (it == m_pending.end()) {
            m.set_return(m_settled.count(id) ? 0u : ERROR_INVALID_PARAMETER);
            return;
        }
        pending = it->second;
        m_pending.erase(it);
        m_settled.insert(id);
    }
    {
        std::lock_guard lock(pending->mutex);
        if (pending->finished) {
            m.set_return(0);
            return;
        }
        pending->finished = true;
    }
    auto& mem = m.memory();
    (void)mem.write_u32(pending->result + 4, ERROR_CANCELLED);
    if (pending->is64) (void)mem.write_u64(pending->result + 16, 0);
    else (void)mem.write_u32(pending->result + 16, 0);
    if (m_guest_call) {
        const u64 args[2] = {pending->context, pending->result};
        (void)m_guest_call(pending->callback, args, 2, pending->is64);
    }
    m.set_return(0);
}

// -----------------------------------------------------------------------------
// DnsWriteQuestionToBuffer_W / _UTF8
// -----------------------------------------------------------------------------

void DnsapiManager::write_question(Marshaler& m, bool wide) {
    // BOOL DnsWriteQuestionToBuffer_*(PDNS_MESSAGE_BUFFER pDnsBuffer,
    //     PDWORD pdwBufferSize, PCxSTR pszName, WORD wType, WORD Xid,
    //     BOOL fRecursionDesired)
    const GuestAddr buffer = m.arg_ptr(0);
    const GuestAddr size_ptr = m.arg_ptr(1);
    const GuestAddr name_ptr = m.arg_ptr(2);
    const u16 type = static_cast<u16>(m.arg(3));
    const u16 xid = static_cast<u16>(m.arg(4));
    const bool rd = static_cast<u32>(m.arg(5)) != 0;
    if (size_ptr == 0) {
        m.set_return(0);
        return;
    }
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    if (capacity < dnswire::kQuestionBufferMinimum || buffer == 0) {
        (void)m.write_u32(size_ptr, dnswire::kQuestionBufferMinimum);
        m.set_return(0);
        return;
    }
    std::string name;
    if (name_ptr != 0) {
        if (wide) {
            std::u16string w;
            for (u32 i = 0; i < 1024; ++i) {
                const u16 ch = m.read_u16(name_ptr + i * 2).value_or(0);
                if (ch == 0) break;
                w.push_back(static_cast<char16_t>(ch));
            }
            name = dnsrec::utf16_to_utf8(w);
        } else {
            for (u32 i = 0; i < 1024; ++i) {
                const u8 ch = m.read_u8(name_ptr + i).value_or(0);
                if (ch == 0) break;
                name.push_back(static_cast<char>(ch));
            }
        }
    }
    std::vector<u8> message;
    bool empty = false;
    usize unwritten = std::string::npos;
    const bool ok = dnswire::encode_question(name, type, xid, rd, message, empty, unwritten);
    for (usize i = 0; i < message.size(); ++i) {
        if (i == unwritten) continue;
        (void)m.write_u8(buffer + i, message[i]);
    }
    if (!ok) {
        m.set_return(0);
        return;
    }
    if (empty) set_last_error(ERROR_INVALID_PARAMETER);
    (void)m.write_u32(size_ptr, static_cast<u32>(message.size()));
    m.set_return(1);
}

void DnsapiManager::impl_DnsWriteQuestionToBuffer_W(Marshaler& m) { write_question(m, true); }
void DnsapiManager::impl_DnsWriteQuestionToBuffer_UTF8(Marshaler& m) { write_question(m, false); }

// -----------------------------------------------------------------------------
// DnsExtractRecordsFromMessage_W / _UTF8
// -----------------------------------------------------------------------------

void DnsapiManager::extract_records(Marshaler& m, bool wide) {
    // DNS_STATUS DnsExtractRecordsFromMessage_*(PDNS_MESSAGE_BUFFER pDnsBuffer,
    //     WORD wMessageLength, PDNS_RECORD* ppRecord)
    const GuestAddr buffer = m.arg_ptr(0);
    const u16 length = static_cast<u16>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    if (buffer == 0 || out == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    std::vector<u8> message(length);
    if (length != 0 && m.memory().read_bytes(buffer, message.data(), message.size()).is_err()) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    const auto parsed = dnswire::parse_message(message, true);
    if (parsed.status == ERROR_INVALID_PARAMETER) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    GuestAddr list = 0;
    if (!parsed.records.empty()) {
        list = publish_records(m.memory(), m.cpu_is_64bit(), parsed.records,
                               wide ? CharSet::Unicode : CharSet::Utf8,
                               [](const Record&, usize) { return dnsrec::kFlagRrsetStart; });
        if (list == 0) {
            (void)m.write_ptr(out, 0);
            m.set_return(ERROR_NOT_ENOUGH_MEMORY);
            return;
        }
        if (wide) set_last_error(ERROR_INVALID_PARAMETER);
    }
    (void)m.write_ptr(out, list);
    m.set_return(parsed.status);
}

void DnsapiManager::impl_DnsExtractRecordsFromMessage_W(Marshaler& m) { extract_records(m, true); }
void DnsapiManager::impl_DnsExtractRecordsFromMessage_UTF8(Marshaler& m) { extract_records(m, false); }

}  // namespace vitreo::winapi::dnsapi
