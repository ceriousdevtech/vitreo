#pragma once
/// @file dnsapi.hpp
/// @brief DNSAPI.DLL -- DnsQuery_W / DnsRecordListFree.

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"

#include "dns_records.hpp"
#include "dns_wire.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
}

namespace vitreo::winapi::inline dnsapi {

class DnsapiManager {
public:
    DnsapiManager() = default;
    ~DnsapiManager();

    void impl_DnsQuery_A(Marshaler& m);
    void impl_DnsQuery_W(Marshaler& m);
    void impl_DnsQuery_UTF8(Marshaler& m);
    void impl_DnsQueryEx(Marshaler& m);
    void impl_DnsCancelQuery(Marshaler& m);
    void impl_DnsWriteQuestionToBuffer_W(Marshaler& m);
    void impl_DnsWriteQuestionToBuffer_UTF8(Marshaler& m);
    void impl_DnsExtractRecordsFromMessage_W(Marshaler& m);
    void impl_DnsExtractRecordsFromMessage_UTF8(Marshaler& m);
    void impl_DnsRecordListFree(Marshaler& m);
    void impl_DnsFree(Marshaler& m);

    /// DNS_SERVICE_INSTANCE constructors. Layout measured with cl against
    /// Windows SDK 10.0.26100.0 windns.h (x64 size 72, x86 size 40).
    void impl_DnsServiceConstructInstance(Marshaler& m);
    void impl_DnsServiceCopyInstance(Marshaler& m);
    void impl_DnsServiceFreeInstance(Marshaler& m);
    void impl_DnsServiceBrowse(Marshaler& m);
    void impl_DnsServiceBrowseCancel(Marshaler& m);
    void impl_DnsServiceResolve(Marshaler& m);
    void impl_DnsServiceResolveCancel(Marshaler& m);
    void impl_DnsServiceRegister(Marshaler& m);
    void impl_DnsServiceDeRegister(Marshaler& m);
    void impl_DnsServiceRegisterCancel(Marshaler& m);

    /// Nested guest call. Same shape as Kernel32ExtManager::GuestCall.
    /// Unset means a resolve that would need a callback fails instead of
    /// reporting DNS_REQUEST_PENDING with nobody to deliver the instance to.
    using GuestCall = std::function<u64(GuestAddr, const u64*, usize, bool)>;
    void set_guest_call(GuestCall call) { m_guest_call = std::move(call); }
    /// Creates the guest thread DnsQueryEx's completion routine runs on.
    void set_thread_manager(ThreadManager* threads) { m_threads = threads; }
    /// The computer's DNS host name (GetComputerNameEx ComputerNameDnsHostname).
    void set_host_name_provider(std::function<std::string()> provider) {
        m_host_name_provider = std::move(provider);
    }
    /// The guest's hosts file (%SystemRoot%\System32\drivers\etc\hosts), or
    /// nullopt when it cannot be read.
    void set_hosts_file_reader(std::function<std::optional<std::string>()> reader) {
        m_hosts_reader = std::move(reader);
    }

    /// One query's answer (dns_query.cpp).
    struct QueryOutcome {
        u32 status = 0;
        std::vector<dnswire::Record> records;
        bool local = false;     ///< answered without a wire query
        bool literal = false;   ///< the name was an address literal
    };
    /// Resolve @p name. @p allow_wire false stops before a wire query with
    /// DNS_REQUEST_PENDING (DnsQueryEx's asynchronous form).
    [[nodiscard]] QueryOutcome resolve(const std::string& name, u16 type, u64 options,
                                       const std::vector<std::array<u8, 28>>& servers,
                                       bool allow_wire);

private:
    void dns_query(Marshaler& m, dnsrec::CharSet charset);
    void write_question(Marshaler& m, bool wide);
    void extract_records(Marshaler& m, bool wide);
    [[nodiscard]] GuestAddr publish_records(GuestMemory& memory, bool is64,
                                            const std::vector<dnswire::Record>& records,
                                            dnsrec::CharSet charset,
                                            const dnsrec::ExtraFlags& extra);
    [[nodiscard]] GuestAddr alloc_guest_memory(GuestMemory& memory, u32 bytes);
    void free_guest_memory(GuestMemory& memory, GuestAddr addr);
    [[nodiscard]] GuestAddr alloc_guest(Marshaler& m, u32 bytes);
    void free_guest(Marshaler& m, GuestAddr addr);
    [[nodiscard]] GuestAddr build_service_instance(
        Marshaler& m, const std::vector<u16>& name, const std::vector<u16>& host,
        const u8* ip4, const u8* ip6, u16 port, u16 priority, u16 weight,
        const std::vector<std::vector<u16>>& keys,
        const std::vector<std::vector<u16>>& values, u32 interface_index);

    struct LiveQuery {
        void* ref = nullptr;
        GuestAddr instance = 0;
    };

    std::mutex m_mu;
    std::unordered_map<GuestAddr, u32> m_allocs;
    std::unordered_set<u64> m_resolve_cancels;
    std::unordered_map<u64, LiveQuery> m_live;
    GuestAddr m_next_base = 0x6F800000u;
    u64 m_next_cancel = 1;
    GuestCall m_guest_call;
    ThreadManager* m_threads = nullptr;
    std::function<std::string()> m_host_name_provider;
    std::function<std::optional<std::string>()> m_hosts_reader;

    struct CacheEntry {
        u32 status = 0;
        std::vector<dnswire::Record> records;
        std::chrono::steady_clock::time_point expires;
    };
    std::unordered_map<std::string, CacheEntry> m_cache;   ///< m_mu

    struct PendingQuery {
        std::mutex mutex;
        bool finished = false;   ///< completed or cancelled (mutex)
        GuestAddr callback = 0;
        GuestAddr context = 0;
        GuestAddr result = 0;
        bool is64 = false;
        u64 options = 0;
    };
    std::unordered_map<u64, std::shared_ptr<PendingQuery>> m_pending;   ///< m_mu
    std::unordered_set<u64> m_settled;                                  ///< m_mu
    u64 m_next_query = 1;
};

DllExports create_dnsapi_thunks(DnsapiManager& mgr);

} // namespace vitreo::winapi::dnsapi
