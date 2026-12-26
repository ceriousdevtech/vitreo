// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_addrinfoex.cpp
/// @brief GetAddrInfoExW/A, GetAddrInfoExCancel, GetAddrInfoExOverlappedResult
///
/// Contract: Microsoft Learn (ws2tcpip.h) plus
/// tools/oracle_probe/ws2_addrinfoex_probe (x86 = x64):
///   - Without an OVERLAPPED the call is synchronous, and a timeout, completion
///     routine or handle pointer is WSAEINVAL.
///   - An OVERLAPPED needs an event or a routine, not both and not neither, and
///     a timeout above zero, else WSAEINVAL.
///   - What needs no lookup -- an address literal, no name, a bad argument or
///     service -- is answered by the call itself: no event, no routine, and
///     OVERLAPPED.Internal stays WSAEINPROGRESS.
///   - Otherwise WSA_IO_PENDING. On completion Pointer is ppResult, Internal the
///     Winsock error (InternalHigh is left alone), then the event is set or the
///     routine called on a system thread.
///   - GetAddrInfoExCancel completes the request with WSA_E_CANCELLED before it
///     returns 0, the routine on the calling thread; WSA_INVALID_HANDLE for a
///     request that is not pending.
///   - GetAddrInfoExA has no asynchronous form.
///
/// One difference: for some absent names Windows passes the routine WSANO_DATA
/// while Internal is WSAHOST_NOT_FOUND (routine invalid_name); here both are the
/// error the synchronous call returns.

#include "winapi/networking/ws2_32/ws2_addrinfoex.hpp"

#include "core/memory/guest_memory.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/networking/net_recorder.hpp"
#include "winapi/networking/ws2_32/ws2_32.hpp"
#include "winapi/networking/ws2_32/ws2_32_internal.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>

#include <pthread.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

constexpr u32 kServiceNotFound = 10108;  // WSASERVICE_NOT_FOUND
constexpr u32 kCancelled = 10111;        // WSA_E_CANCELLED
constexpr u32 kInvalidHandle = 6;        // WSA_INVALID_HANDLE

void write_pointer(GuestMemory& memory, GuestAddr at, bool is_64bit, u64 value) {
    if (is_64bit) (void)memory.write_u64(at, value);
    else (void)memory.write_u32(at, static_cast<u32>(value));
}

/// OVERLAPPED: Internal 0, InternalHigh, Pointer, hEvent.
GuestAddr pointer_field(GuestAddr overlapped, bool is_64bit) {
    return overlapped + (is_64bit ? 16 : 8);
}
Handle event_of(GuestMemory& memory, GuestAddr overlapped, bool is_64bit) {
    return static_cast<Handle>(is_64bit ? memory.read_u64(overlapped + 24).value_or(0)
                                        : memory.read_u32(overlapped + 16).value_or(0));
}

/// Lay the result out as an ADDRINFOEXW/A list, which FreeAddrInfoEx releases
/// as one block; 0 when there is no memory. ai_blob and ai_provider stay NULL.
GuestAddr publish(Ws2Manager& mgr, GuestMemory& memory, bool is_64bit, bool wide,
                  const WinAiResult& result, int protocol) {
    const u32 entry_size = is_64bit ? 72 : 44;
    const u32 pointer = is_64bit ? 8 : 4;
    const usize count = result.entries.size();
    // DNS names are ASCII; anything else becomes '?'.
    const usize name_bytes = result.has_canon ? (result.canon.size() + 1) * (wide ? 2 : 1) : 0;
    const usize addresses = count * static_cast<usize>(kWinSockaddrIn6Bytes);
    const usize total = count * entry_size + addresses + name_bytes;
    const GuestAddr base = mgr.addrinfo_alloc(static_cast<u32>(total));
    if (base == 0) return 0;
    GuestAddr address = base + count * entry_size;
    const GuestAddr name = address + addresses;
    for (usize i = 0; name_bytes != 0 && i <= result.canon.size(); ++i) {
        const char c = i < result.canon.size() ? result.canon[i] : '\0';
        const char ascii = static_cast<unsigned char>(c) < 0x80 ? c : '?';
        if (wide) (void)memory.write_u16(name + i * 2, static_cast<u16>(ascii));
        else (void)memory.write_u8(name + i, static_cast<u8>(ascii));
    }
    for (usize i = 0; i < count; ++i) {
        const WinAi& entry = result.entries[i];
        const GuestAddr at = base + i * entry_size;
        (void)memory.write_u32(at + 0, entry.flags);
        (void)memory.write_u32(at + 4, entry.ss.ss_family == AF_INET6 ? kWinAfInet6 : kWinAfInet);
        (void)memory.write_u32(at + 8, static_cast<u32>(result.socktype));
        (void)memory.write_u32(at + 12, static_cast<u32>(protocol));
        const u32 length = write_win_sockaddr(memory, address,
                                              static_cast<u32>(kWinSockaddrIn6Bytes), entry.ss);
        const u64 fields[] = {
            length,                                    // ai_addrlen
            i == 0 && name_bytes != 0 ? name : 0,      // ai_canonname
            address,                                   // ai_addr
            0,                                         // ai_blob
            0,                                         // ai_bloblen
            0,                                         // ai_provider
            i + 1 < count ? at + entry_size : 0,       // ai_next
        };
        GuestAddr field = at + 16;
        for (const u64 value : fields) {
            write_pointer(memory, field, is_64bit, value);
            field += pointer;
        }
        address += length;
    }
    return base;
}

/// The providers here serve DNS names (NS_ALL, NS_DNS). Windows refuses the
/// Bluetooth and peer-name spaces' queries as malformed and has nobody to ask
/// for the others (ns_local).
u32 namespace_error(u32 name_space) {
    switch (name_space) {
    case 0: case 12: return 0;
    case 16: case 38: case 39: return WSAEINVAL;
    default: return kServiceNotFound;
    }
}

/// Arguments common to the W and A forms, read; 0 or the error.
struct ExCall {
    WinAiRequest query;
    GuestAddr result = 0;
};

u32 read_call(Marshaler& m, bool wide, ExCall& call) {
    const auto text = [&](GuestAddr at, usize limit, bool& given, std::string& out) {
        if (at == 0) return true;
        auto read = wide ? m.read_wide_string(at, limit) : m.read_ansi_string(at, limit);
        if (read.is_err()) return false;
        given = true;
        out = read.value();
        return true;
    };
    WinAiRequest& rq = call.query;
    if (!text(m.arg_ptr(0), 1025, rq.node_given, rq.node) ||
        !text(m.arg_ptr(1), 64, rq.serv_given, rq.serv)) {
        return WSAEFAULT;
    }
    const GuestAddr hints = m.arg_ptr(4);
    if (hints == 0) return 0;
    GuestMemory& memory = m.memory();
    const bool is_64bit = m.cpu_is_64bit();
    const u32 pointer = is_64bit ? 8 : 4;
    const auto field = [&](u32 index) {  // ai_addrlen is 0, ai_next 6
        const GuestAddr at = hints + 16 + index * pointer;
        return is_64bit ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0);
    };
    const auto flags = memory.read_u32(hints + 0), family = memory.read_u32(hints + 4),
               socktype = memory.read_u32(hints + 8), protocol = memory.read_u32(hints + 12);
    if (flags.is_err() || family.is_err() || socktype.is_err() || protocol.is_err()) {
        return WSAEFAULT;
    }
    // ai_addrlen, ai_canonname, ai_addr and ai_next (hints_*).
    if (field(0) != 0 || field(1) != 0 || field(2) != 0 || field(6) != 0) return WSANO_RECOVERY;
    rq.flags = flags.value();
    rq.family = static_cast<int>(family.value());
    rq.socktype = static_cast<int>(socktype.value());
    rq.protocol = static_cast<int>(protocol.value());
    return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// AddrInfoLookups
// ---------------------------------------------------------------------------

struct AddrInfoLookups::State {
    struct Answer {
        u32 handle = 0;
        u32 error = 0;
        WinAiResult result;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::map<u32, Request> pending;
    std::deque<Answer> answers;
    Resolve resolve = [](const std::string& host_name, const WinAiRequest& query,
                         WinAiResult& result) {
        return resolve_windows(host_name, query, result);
    };
    u32 next_handle = 0x00A10000;
    bool stopping = false;
};

AddrInfoLookups::AddrInfoLookups(Complete complete)
    : m_state(std::make_shared<State>()), m_complete(std::move(complete)) {}

AddrInfoLookups::~AddrInfoLookups() { stop(); }

void AddrInfoLookups::start(Request request, const std::string& host_name,
                            const std::function<void(u32 handle)>& started) {
    State& state = *m_state;
    u32 handle = 0;
    WinAiRequest query = request.query;
    const u32 refusal = request.refusal;
    Resolve resolve;
    {
        std::lock_guard lock(state.mutex);
        if (state.stopping) return;
        do {
            state.next_handle += 4;
        } while (state.next_handle == 0 || state.pending.contains(state.next_handle));
        handle = state.next_handle;
        resolve = state.resolve;
        started(handle);
        state.pending.emplace(handle, std::move(request));
        if (refusal != 0) state.answers.push_back({handle, refusal, {}});
        if (!m_worker.joinable()) m_worker = std::thread([this] { run(); });
    }
    state.changed.notify_all();
    if (refusal != 0) return;
    // The host resolver cannot be interrupted: a lookup whose request timed out
    // or was cancelled runs to its end and is dropped, as Learn says of Windows.
    std::thread([shared = m_state, handle, host_name, query = std::move(query),
                 resolve = std::move(resolve)] {
        pthread_setname_np("vitreo-addrinfo");
        State::Answer answer;
        answer.handle = handle;
        answer.error = resolve(host_name, query, answer.result);
        {
            std::lock_guard lock(shared->mutex);
            if (!shared->pending.contains(handle)) return;
            shared->answers.push_back(std::move(answer));
        }
        shared->changed.notify_all();
    }).detach();
}

bool AddrInfoLookups::cancel(u32 handle) {
    std::map<u32, Request>::node_type request;
    {
        std::lock_guard lock(m_state->mutex);
        request = m_state->pending.extract(handle);
    }
    if (!request) return false;
    m_complete(request.mapped(), kCancelled, {}, true);
    return true;
}

void AddrInfoLookups::set_resolver(Resolve resolve) {
    std::lock_guard lock(m_state->mutex);
    m_state->resolve = std::move(resolve);
}

void AddrInfoLookups::stop() {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->stopping = true;
        m_state->pending.clear();
        m_state->answers.clear();
    }
    m_state->changed.notify_all();
    if (m_worker.joinable()) m_worker.join();
}

void AddrInfoLookups::run() {
    pthread_setname_np("vitreo-addrinfo-done");
    State& state = *m_state;
    std::unique_lock lock(state.mutex);
    while (!state.stopping) {
        std::map<u32, Request>::node_type request;
        State::Answer answer;
        if (!state.answers.empty()) {
            answer = std::move(state.answers.front());
            state.answers.pop_front();
            request = state.pending.extract(answer.handle);
            if (!request) continue;  // timed out or cancelled
        } else {
            auto first = state.pending.end();
            for (auto it = state.pending.begin(); it != state.pending.end(); ++it) {
                if (it->second.deadline &&
                    (first == state.pending.end() ||
                     *it->second.deadline < *first->second.deadline)) {
                    first = it;
                }
            }
            if (first == state.pending.end()) {
                state.changed.wait(lock);
                continue;
            }
            const auto deadline = *first->second.deadline;
            if (std::chrono::steady_clock::now() < deadline) {
                state.changed.wait_until(lock, deadline);
                continue;
            }
            request = state.pending.extract(first);
            answer.error = WSAETIMEDOUT;
        }
        lock.unlock();
        m_complete(request.mapped(), answer.error, answer.result, false);
        lock.lock();
    }
}

void Ws2Manager::complete_addrinfo(const AddrInfoLookups::Request& request, u32 error,
                                   const WinAiResult& result, bool here) {
    if (m_memory == nullptr) return;
    GuestMemory& memory = *m_memory;
    const bool is_64bit = request.is_64bit;
    GuestAddr list = 0;
    if (error == 0) {
        list = publish(*this, memory, is_64bit, true, result, request.query.protocol);
        if (list == 0) error = WSA_NOT_ENOUGH_MEMORY;
    }
    networking::record_result(
        "complete GetAddrInfoExW", error,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                  request.started).count());
    write_pointer(memory, request.result, is_64bit, list);
    write_pointer(memory, pointer_field(request.overlapped, is_64bit), is_64bit, request.result);
    const Handle event = event_of(memory, request.overlapped, is_64bit);
    // The guest may look at the result as soon as Internal says it is there.
    std::atomic_thread_fence(std::memory_order_release);
    write_pointer(memory, request.overlapped, is_64bit, error);
    if (request.routine != 0) {
        m_lookup_routine(request.routine, error, request.overlapped, is_64bit, here);
    } else if (m_sync_manager != nullptr) {
        (void)m_sync_manager->set_event(event & ~Handle{1});
    }
}

// ---------------------------------------------------------------------------
// The calls
// ---------------------------------------------------------------------------

void impl_FreeAddrInfoExW(Marshaler& m, Ws2Manager& mgr) {
    // void FreeAddrInfoEx[W](PADDRINFOEX pAddrInfoEx)
    mgr.addrinfo_free(m.arg_ptr(0));
    m.set_return(0);
}

void impl_GetAddrInfoExCancel(Marshaler& m, Ws2Manager& mgr) {
    // INT GetAddrInfoExCancel(LPHANDLE lpHandle)
    const GuestAddr at = m.arg_ptr(0);
    const u64 handle = at == 0 ? 0
                       : m.cpu_is_64bit() ? m.memory().read_u64(at).value_or(0)
                                          : m.memory().read_u32(at).value_or(0);
    if (handle == 0 || handle > 0xFFFFFFFFu ||
        !mgr.addrinfo_lookups().cancel(static_cast<u32>(handle))) {
        m.set_return(kInvalidHandle);  // the last error is left alone (cancel_null)
        return;
    }
    mgr.set_last_error(kCancelled);
    m.set_return(0);
}

void impl_GetAddrInfoExOverlappedResult(Marshaler& m, Ws2Manager&) {
    // INT GetAddrInfoExOverlappedResult(LPOVERLAPPED lpOverlapped)
    const GuestAddr overlapped = m.arg_ptr(0);
    const u32 result =
        overlapped == 0 ? WSAEINVAL : m.memory().read_u32(overlapped).value_or(WSAEINVAL);
    std::atomic_thread_fence(std::memory_order_acquire);
    m.set_return(result);
}

void impl_GetAddrInfoExA(Marshaler& m, Ws2Manager& mgr) {
    // As GetAddrInfoExW, with timeout, lpOverlapped, lpCompletionRoutine and
    // lpNameHandle NULL.
    if (!require_winsock(mgr, m, Ws2NotInitReturn::ErrorAsReturn)) return;
    ExCall call;
    call.result = m.arg_ptr(5);
    GuestMemory& memory = m.memory();
    const bool is_64bit = m.cpu_is_64bit();
    const auto finish = [&](u32 error, GuestAddr list) {
        if (call.result != 0) write_pointer(memory, call.result, is_64bit, list);
        mgr.set_last_error(error);
        m.set_return(error);
    };
    if (call.result == 0 || m.arg_ptr(6) != 0 || m.arg_ptr(7) != 0 || m.arg_ptr(8) != 0 ||
        m.arg_ptr(9) != 0) {
        return finish(WSAEINVAL, 0);
    }
    if (const u32 error = read_call(m, false, call)) return finish(error, 0);
    const std::string host_name = mgr.host_name();
    WinAiResult result;
    bool lookup = false;
    u32 error = resolve_windows(host_name, call.query, result, &lookup);
    if (error == 0 && lookup) {
        error = m.arg_ptr(3) != 0 ? kServiceNotFound
                                  : namespace_error(static_cast<u32>(m.arg(2)));
        if (error == 0) error = resolve_windows(host_name, call.query, result);
    }
    if (error != 0) return finish(error, 0);
    const GuestAddr list = publish(mgr, memory, is_64bit, false, result, call.query.protocol);
    finish(list != 0 ? 0 : WSA_NOT_ENOUGH_MEMORY, list);
}

void impl_GetAddrInfoExW(Marshaler& m, Ws2Manager& mgr) {
    // INT GetAddrInfoExW(PCWSTR pName, PCWSTR pServiceName, DWORD dwNameSpace,
    //   LPGUID lpNspId, const ADDRINFOEXW* hints, PADDRINFOEXW* ppResult,
    //   timeval* timeout, LPOVERLAPPED lpOverlapped,
    //   LPLOOKUPSERVICE_COMPLETION_ROUTINE lpCompletionRoutine,
    //   LPHANDLE lpNameHandle)
    if (!require_winsock(mgr, m, Ws2NotInitReturn::ErrorAsReturn)) return;
    ExCall call;
    const u32 name_space = static_cast<u32>(m.arg(2));
    const GuestAddr provider = m.arg_ptr(3);
    call.result = m.arg_ptr(5);
    const GuestAddr timeout = m.arg_ptr(6);
    const GuestAddr overlapped = m.arg_ptr(7);
    const GuestAddr routine = m.arg_ptr(8);
    const GuestAddr handle_out = m.arg_ptr(9);
    GuestMemory& memory = m.memory();
    const bool is_64bit = m.cpu_is_64bit();
    const auto finish = [&](u32 error, GuestAddr list = 0) {
        if (call.result != 0) write_pointer(memory, call.result, is_64bit, list);
        mgr.set_last_error(error);
        m.set_return(error);
    };
    if (handle_out != 0) write_pointer(memory, handle_out, is_64bit, 0);
    if (call.result == 0) return finish(WSAEINVAL);
    if (const u32 error = read_call(m, true, call)) return finish(error);
    // Comes before the OVERLAPPED is touched (no_name_no_service).
    if (!call.query.node_given && !call.query.serv_given) return finish(WSAHOST_NOT_FOUND);

    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (overlapped == 0) {
        if (timeout != 0 || routine != 0 || handle_out != 0) return finish(WSAEINVAL);
    } else {
        write_pointer(memory, overlapped, is_64bit, WSAEINPROGRESS);
        const bool has_event = event_of(memory, overlapped, is_64bit) != 0;
        if (has_event == (routine != 0)) return finish(WSAEINVAL);
        if (timeout != 0) {
            const auto sec = memory.read_u32(timeout), usec = memory.read_u32(timeout + 4);
            if (sec.is_err() || usec.is_err()) return finish(WSAEFAULT);
            const auto seconds = static_cast<i32>(sec.value());
            const auto micros = static_cast<i32>(usec.value());
            if (seconds < 0 || micros < 0 || (seconds == 0 && micros == 0)) {
                return finish(WSAEINVAL);  // tv
            }
            deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds) +
                       std::chrono::microseconds(micros);
        }
    }

    const std::string host_name = mgr.host_name();
    WinAiResult result;
    bool lookup = false;
    u32 error = resolve_windows(host_name, call.query, result, &lookup);
    if (error == 0 && lookup) {
        // No provider answers to its own GUID, not even the DNS one
        // (provider_dns_local).
        if (provider != 0) return finish(kServiceNotFound);
        error = namespace_error(name_space);
        if (overlapped != 0) {
            if (routine != 0 && !mgr.has_lookup_routine()) {
                static std::atomic<bool> logged{false};
                if (!logged.exchange(true)) {
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ws2_32!GetAddrInfoExW: "
                                         "completion routine without a guest thread runner\n");
                }
                return finish(WSAEOPNOTSUPP);
            }
            AddrInfoLookups::Request request;
            request.query = std::move(call.query);
            request.refusal = error;
            request.result = call.result;
            request.overlapped = overlapped;
            request.routine = routine;
            request.is_64bit = is_64bit;
            request.deadline = deadline;
            finish(WSA_IO_PENDING);
            mgr.addrinfo_lookups().start(std::move(request), host_name, [&](u32 handle) {
                if (handle_out != 0) write_pointer(memory, handle_out, is_64bit, handle);
            });
            return;
        }
        if (error == 0) error = resolve_windows(host_name, call.query, result);
    }
    if (error != 0) return finish(error);
    const GuestAddr list = publish(mgr, memory, is_64bit, true, result, call.query.protocol);
    ipc::ipc_log("GetAddrInfoExW -> %s count=%zu", list != 0 ? "ok" : "no memory",
                 result.entries.size());
    finish(list != 0 ? 0 : WSA_NOT_ENOUGH_MEMORY, list);
}

} // namespace vitreo::winapi::ws2_32
