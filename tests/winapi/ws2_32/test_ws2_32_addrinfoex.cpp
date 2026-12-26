/// @file test_ws2_32_addrinfoex.cpp
/// @brief GetAddrInfoEx: synchronous, overlapped with an event or a routine,
///        timeout and cancel, pinned to tools/oracle_probe/
///        ws2_addrinfoex_probe.expected (x64) and .x86.expected (the same
///        lines). The comments name the probe's lines.
///
/// "localhost" and literals need no network. Names that take a while, or do not
/// exist, come from a resolver of the test.

#include "ws2_32_contract_fixture.hpp"

#include <atomic>
#include <condition_variable>

using namespace vitreo;
using namespace vitreo::winapi;

namespace vitreo::winapi::ws2_contract_test {

class Ws2AddrInfoExTest : public Ws2ContractTest {
protected:
    static constexpr GuestAddr kName = kData + 0x1000, kService = kData + 0x1100,
                               kHints = kData + 0x1200, kResult = kData + 0x1300,
                               kOv = kData + 0x1340, kTimeout = kData + 0x1380,
                               kHandle = kData + 0x13C0, kProvider = kData + 0x1400;
    static constexpr u32 kRoutine = 0x401000;
    static constexpr u32 kPending = 997, kInProgress = 10036, kInvalidArgument = 10022,
                         kNotFound = 11001, kCancelled = 10111, kNoService = 10108,
                         kNoHandle = 6;
    static constexpr u32 kStale = 0x1234;

    struct Call {
        const char* name = "localhost";
        const char* service = "80";
        u32 name_space = 12;
        bool provider = false;
        bool hints = true;
        bool overlapped = true;
        bool event = true;
        bool routine = false;
        bool handle = true;
        std::optional<std::pair<i32, i32>> timeout;
        const char* api = "GetAddrInfoExW";
    };
    struct RoutineCall {
        u32 error = 0;
        GuestAddr overlapped = 0;
        bool here = false;
        std::thread::id thread;
        u32 internal = 0;
        GuestAddr result = 0;
    };

    void SetUp() override {
        Ws2ContractTest::SetUp();
        startup();
        mgr_.set_lookup_routine_runner([this](GuestAddr routine, u32 error, GuestAddr overlapped,
                                              bool is_64bit, bool here) {
            EXPECT_EQ(routine, kRoutine);
            EXPECT_EQ(is_64bit, is64());
            std::lock_guard lock(mutex_);
            routines_.push_back({error, overlapped, here, std::this_thread::get_id(),
                                 internal(), ptr(kResult)});
            changed_.notify_all();
        });
        mgr_.addrinfo_lookups().set_resolver(
            [this](const std::string& host_name, const WinAiRequest& query, WinAiResult& result) {
                if (query.node == "slow.test") {
                    std::unique_lock lock(mutex_);
                    ++slow_;
                    changed_.notify_all();
                    changed_.wait(lock, [&] { return answer_slow_; });
                    WinAiRequest local = query;
                    local.node = "localhost";
                    const u32 error = resolve_windows(host_name, local, result);
                    --slow_;
                    changed_.notify_all();
                    return error;
                }
                if (query.node == "absent.test") return kNotFound;
                return resolve_windows(host_name, query, result);
            });
        hints(2);
        event_ = sync_->create_event(true, false, "");
    }
    void TearDown() override {
        release_slow();
        {
            std::unique_lock lock(mutex_);
            EXPECT_TRUE(changed_.wait_for(lock, std::chrono::seconds(5),
                                          [&] { return slow_ == 0; }));
        }
        Ws2ContractTest::TearDown();
    }

    void release_slow() {
        std::lock_guard lock(mutex_);
        answer_slow_ = true;
        changed_.notify_all();
    }
    void wait_for_slow_lookup() {
        std::unique_lock lock(mutex_);
        ASSERT_TRUE(changed_.wait_for(lock, std::chrono::seconds(5), [&] { return slow_ > 0; }));
    }
    void put_ptr(GuestAddr at, u64 value) {
        if (is64()) (void)mem_.write_u64(at, value);
        else (void)mem_.write_u32(at, static_cast<u32>(value));
    }
    void put_text(GuestAddr at, const std::string& text, bool wide) {
        for (usize i = 0; i <= text.size(); ++i) {
            const char c = i < text.size() ? text[i] : '\0';
            if (wide) (void)mem_.write_u16(at + i * 2, static_cast<u16>(c));
            else (void)mem_.write_u8(at + i, static_cast<u8>(c));
        }
    }
    void hints(u32 family, u32 socktype = 1, u32 flags = 0) {
        (void)mem_.write_bytes(kHints, std::vector<Byte>(80, 0).data(), 80);
        (void)mem_.write_u32(kHints + 0, flags);
        (void)mem_.write_u32(kHints + 4, family);
        (void)mem_.write_u32(kHints + 8, socktype);
    }
    u32 internal() { return static_cast<u32>(ptr(kOv)); }
    u64 internal_high() { return ptr(kOv + (is64() ? 8 : 4)); }
    u64 pointer() { return ptr(kOv + (is64() ? 16 : 8)); }

    u32 lookup(const Call& c) {
        const bool wide = std::string(c.api).back() == 'W';
        if (c.name != nullptr) put_text(kName, c.name, wide);
        if (c.service != nullptr) put_text(kService, c.service, wide);
        (void)sync_->reset_event(event_);
        (void)mem_.write_bytes(kOv, std::vector<Byte>(32, 0).data(), 32);
        put_ptr(kOv, 0x77);
        put_ptr(kOv + (is64() ? 8 : 4), 0x88);
        if (c.event) put_ptr(kOv + (is64() ? 24 : 16), event_);
        put_ptr(kResult, kStale);
        put_ptr(kHandle, 0x5678);
        if (c.timeout) {
            (void)mem_.write_u32(kTimeout, static_cast<u32>(c.timeout->first));
            (void)mem_.write_u32(kTimeout + 4, static_cast<u32>(c.timeout->second));
        }
        const u32 rc = rc32(call(c.api, {c.name != nullptr ? kName : 0,
                                         c.service != nullptr ? kService : 0, c.name_space,
                                         c.provider ? kProvider : 0, c.hints ? kHints : 0, kResult,
                                         c.timeout ? kTimeout : 0, c.overlapped ? kOv : 0,
                                         c.routine ? kRoutine : 0, c.handle ? kHandle : 0}));
        EXPECT_EQ(wsa_error(), rc);
        return rc;
    }
    bool signaled(u32 ms = 5000) {
        return sync_->wait_for_single_object(event_, ms) == WAIT_OBJECT_0;
    }
    u32 overlapped_result(GuestAddr at = kOv) {
        return rc32(call("GetAddrInfoExOverlappedResult", {at}));
    }
    u32 cancel() { return rc32(call("GetAddrInfoExCancel", {kHandle})); }

    /// One AF_INET entry for 127.0.0.1; frees it.
    void expect_loopback(u16 port = 80) {
        const GuestAddr entry = ptr(kResult);
        ASSERT_NE(entry, 0u);
        ASSERT_NE(entry, kStale);
        const u32 p = is64() ? 8 : 4;
        EXPECT_EQ(mem_.read_u32(entry + 4).value(), 2u);
        EXPECT_EQ(mem_.read_u32(entry + 8).value(), 1u);
        EXPECT_EQ(ptr(entry + 16), 16u);
        const GuestAddr address = ptr(entry + 16 + 2 * p);
        EXPECT_EQ(mem_.read_u16(address).value(), 2u);
        EXPECT_EQ(mem_.read_u16(address + 2).value(), htons(port));
        EXPECT_EQ(mem_.read_u32(address + 4).value(), htonl(INADDR_LOOPBACK));
        for (u32 field = 3; field <= 6; ++field) EXPECT_EQ(ptr(entry + 16 + field * p), 0u);
        (void)call("FreeAddrInfoExW", {entry});
    }
    /// The state after a request that completed: @p error, Pointer, InternalHigh.
    void expect_completed(u32 error) {
        EXPECT_EQ(internal(), error);
        EXPECT_EQ(overlapped_result(), error);
        EXPECT_EQ(internal_high(), 0x88u);
        EXPECT_EQ(pointer(), kResult);
        if (error == 0) expect_loopback();
        else EXPECT_EQ(ptr(kResult), 0u);
        EXPECT_EQ(cancel(), kNoHandle);  // cancel_after_completion
    }
    /// The state after a call that answered by itself.
    void expect_answered(bool overlapped_used = true) {
        EXPECT_EQ(internal(), overlapped_used ? kInProgress : 0x77u);
        EXPECT_EQ(internal_high(), 0x88u);
        EXPECT_EQ(pointer(), 0u);
        EXPECT_EQ(ptr(kHandle), 0u);
        EXPECT_FALSE(signaled(0));
        std::lock_guard lock(mutex_);
        EXPECT_TRUE(routines_.empty());
    }
    std::optional<RoutineCall> routine_called(u32 ms = 5000) {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, std::chrono::milliseconds(ms),
                               [&] { return !routines_.empty(); })) {
            return std::nullopt;
        }
        const RoutineCall out = routines_.front();
        routines_.erase(routines_.begin());
        return out;
    }

    Handle event_ = 0;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<RoutineCall> routines_;
    int slow_ = 0;
    bool answer_slow_ = false;
};

// synchronous: literal*, no_names, *_timeout_*, ns_local, provider_*, hints_*
TEST_P(Ws2AddrInfoExTest, SynchronousCallTakesNoAsynchronousArgument) {
    const Call plain{.overlapped = false, .handle = false};
    for (const char* name : {"127.0.0.1", "localhost"}) {
        SCOPED_TRACE(name);
        Call c = plain;
        c.name = name;
        EXPECT_EQ(lookup(c), 0u);
        expect_loopback();
        c.handle = true;
        EXPECT_EQ(lookup(c), kInvalidArgument);
        EXPECT_EQ(ptr(kHandle), 0u);
        EXPECT_EQ(ptr(kResult), 0u);
        c.handle = false;
        c.routine = true;
        EXPECT_EQ(lookup(c), kInvalidArgument);
        c.routine = false;
        for (const auto& tv : {std::pair{5, 0}, std::pair{0, 0}, std::pair{-1, 0}}) {
            c.timeout = tv;
            EXPECT_EQ(lookup(c), kInvalidArgument);
            EXPECT_EQ(ptr(kResult), 0u);
        }
    }
    Call c = plain;
    c.name = c.service = nullptr;
    EXPECT_EQ(lookup(c), kNotFound);
    for (const u32 name_space : {0u, 12u, 13u, 14u, 15u, 16u, 32u, 37u, 38u, 39u, 99u}) {
        SCOPED_TRACE(name_space);
        c = plain;
        c.name_space = name_space;
        const bool dns = name_space == 0 || name_space == 12;
        const bool malformed = name_space == 16 || name_space == 38 || name_space == 39;
        EXPECT_EQ(lookup(c), dns ? 0u : malformed ? kInvalidArgument : kNoService);
        if (dns) expect_loopback();
        c.name = "127.0.0.1";
        EXPECT_EQ(lookup(c), 0u);
        expect_loopback();
    }
    c = plain;
    c.provider = true;
    EXPECT_EQ(lookup(c), kNoService);
    c.name = "127.0.0.1";
    EXPECT_EQ(lookup(c), 0u);
    expect_loopback();
    c.provider = false;
    const u32 p = is64() ? 8 : 4;
    for (u32 field = 0; field <= 6; ++field) {  // ai_addrlen ... ai_next
        SCOPED_TRACE(field);
        hints(2);
        put_ptr(kHints + 16 + field * p, kHints);
        const bool refused = field <= 2 || field == 6;
        EXPECT_EQ(lookup(c), refused ? 11003u : 0u);
        if (!refused) expect_loopback();
    }
}

// event: literal*, no_name*, bad_family*, numerichost_local, *_bad_service,
// *_provider_bogus, no_name_canon; routine literal
TEST_P(Ws2AddrInfoExTest, WhatNeedsNoLookupIsAnsweredByTheCall) {
    for (const bool routine : {false, true}) {
        SCOPED_TRACE(routine);
        const Call base{.event = !routine, .routine = routine};
        Call c = base;
        c.name = "127.0.0.1";
        EXPECT_EQ(lookup(c), 0u);
        expect_answered();
        expect_loopback();
        c.service = nullptr;
        EXPECT_EQ(lookup(c), 0u);
        expect_answered();
        expect_loopback(0);
        c = base;
        c.name = nullptr;
        EXPECT_EQ(lookup(c), 0u);
        expect_answered();
        expect_loopback();
        c.service = nullptr;
        EXPECT_EQ(lookup(c), kNotFound);
        expect_answered(false);
        EXPECT_EQ(ptr(kResult), 0u);

        c = base;
        for (const char* name : {"127.0.0.1", "localhost", "absent.test"}) {
            c.name = name;
            c.service = "vitreo-no-service";
            EXPECT_EQ(lookup(c), 10109u) << name;
            expect_answered();
        }
        c.service = "80";
        c.name = "localhost";
        c.provider = true;
        EXPECT_EQ(lookup(c), kNoService);
        expect_answered();
        c.provider = false;
        hints(99);
        EXPECT_EQ(lookup(c), 10047u);
        expect_answered();
        hints(2, 1, 0x4);  // AI_NUMERICHOST
        EXPECT_EQ(lookup(c), kNotFound);
        expect_answered();
        hints(2, 1, 0x2);  // AI_CANONNAME
        c.name = nullptr;
        EXPECT_EQ(lookup(c), kInvalidArgument);
        expect_answered();
        hints(2);
    }
}

// *_neither, *_both, *_event_0, *_event_neg, tv
TEST_P(Ws2AddrInfoExTest, OverlappedNeedsOneCompletionAndARealTimeout) {
    for (const char* name : {"127.0.0.1", "localhost"}) {
        SCOPED_TRACE(name);
        for (const bool both : {false, true}) {
            EXPECT_EQ(lookup({.name = name, .event = both, .routine = both}), kInvalidArgument);
            EXPECT_EQ(ptr(kResult), 0u);
            expect_answered();
        }
        for (const auto& tv : {std::pair{0, 0}, std::pair{-1, 0}, std::pair{0, -1},
                               std::pair{1, -1}, std::pair{-1, 5000000}}) {
            EXPECT_EQ(lookup({.name = name, .timeout = tv}), kInvalidArgument);
            expect_answered();
        }
    }
    for (const auto& tv : {std::pair{10, 0}, std::pair{1, 5000000}, std::pair{2147483647, 0}}) {
        EXPECT_EQ(lookup({.timeout = tv}), kPending);
        EXPECT_TRUE(signaled());
        expect_completed(0);
    }
}

// event local*, invalid_name, local_ns_*; routine local*, invalid_name
TEST_P(Ws2AddrInfoExTest, LookupsCompleteThroughTheEventOrTheRoutine) {
    struct Case {
        const char* name;
        u32 name_space;
        u32 error;
    };
    for (const Case& t : {Case{"localhost", 12, 0}, Case{"localhost", 0, 0},
                          Case{"absent.test", 12, kNotFound}, Case{"localhost", 13, kNoService}}) {
        SCOPED_TRACE(::testing::Message() << t.name << " " << t.name_space);
        ASSERT_EQ(lookup({.name = t.name, .name_space = t.name_space}), kPending);
        EXPECT_NE(ptr(kHandle), 0u);
        EXPECT_NE(ptr(kHandle), 0x5678u);
        ASSERT_TRUE(signaled());
        expect_completed(t.error);

        ASSERT_EQ(lookup({.name = t.name, .name_space = t.name_space, .event = false,
                          .routine = true}),
                  kPending);
        const auto done = routine_called();
        ASSERT_TRUE(done.has_value());
        EXPECT_EQ(done->error, t.error);
        EXPECT_EQ(done->overlapped, kOv);
        EXPECT_FALSE(done->here);
        EXPECT_NE(done->thread, std::this_thread::get_id());
        EXPECT_EQ(done->internal, t.error);  // all in place before the routine runs
        EXPECT_EQ(done->result, ptr(kResult));
        expect_completed(t.error);
    }
    ASSERT_EQ(lookup({.handle = false}), kPending);  // literal_nohandle, local_nohandle
    EXPECT_EQ(ptr(kHandle), 0x5678u);
    ASSERT_TRUE(signaled());
    expect_loopback();
}

// absent_event_100ms, absent_routine_100ms
TEST_P(Ws2AddrInfoExTest, TimeoutEndsTheRequestWhileTheLookupRuns) {
    for (const bool routine : {false, true}) {
        SCOPED_TRACE(routine);
        const auto begin = std::chrono::steady_clock::now();
        ASSERT_EQ(lookup({.name = "slow.test", .event = !routine, .routine = routine,
                          .timeout = std::pair{0, 50000}}),
                  kPending);
        if (routine) {
            const auto done = routine_called();
            ASSERT_TRUE(done.has_value());
            EXPECT_EQ(done->error, 10060u);
            EXPECT_FALSE(done->here);
        } else {
            ASSERT_TRUE(signaled());
        }
        EXPECT_GE(std::chrono::steady_clock::now() - begin, std::chrono::milliseconds(50));
        expect_completed(10060);
    }
    // The late answers change nothing.
    release_slow();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(internal(), 10060u);
    EXPECT_EQ(ptr(kResult), 0u);
}

// cancel absent_event, absent_routine; cancel_null, cancel_null_handle
TEST_P(Ws2AddrInfoExTest, CancelCompletesTheRequestBeforeItReturns) {
    EXPECT_EQ(rc32(call("GetAddrInfoExCancel", {0})), kNoHandle);
    put_ptr(kHandle, 0);
    EXPECT_EQ(cancel(), kNoHandle);
    for (const bool routine : {false, true}) {
        SCOPED_TRACE(routine);
        ASSERT_EQ(lookup({.name = "slow.test", .event = !routine, .routine = routine}), kPending);
        wait_for_slow_lookup();
        EXPECT_EQ(overlapped_result(), kInProgress);
        EXPECT_EQ(ptr(kResult), 0u);
        EXPECT_EQ(pointer(), 0u);
        if (!routine) EXPECT_FALSE(signaled(0));
        const u64 handle = ptr(kHandle);
        EXPECT_EQ(cancel(), 0u);
        EXPECT_EQ(wsa_error(), kCancelled);
        EXPECT_EQ(ptr(kHandle), handle);
        if (routine) {
            const auto done = routine_called(0);
            ASSERT_TRUE(done.has_value());
            EXPECT_EQ(done->error, kCancelled);
            EXPECT_TRUE(done->here);
            EXPECT_EQ(done->thread, std::this_thread::get_id());
        } else {
            EXPECT_TRUE(signaled(0));
        }
        (void)call("WSASetLastError", {57005});
        EXPECT_EQ(cancel(), kNoHandle);  // cancel_again
        EXPECT_EQ(wsa_error(), 57005u);
        expect_completed(kCancelled);
    }
}

// several_*, cleanup_pending
TEST_P(Ws2AddrInfoExTest, OneSlowLookupDoesNotHoldUpAnother) {
    ASSERT_EQ(lookup({.name = "slow.test"}), kPending);
    wait_for_slow_lookup();
    const u64 slow_handle = ptr(kHandle);
    std::vector<Byte> slow_ov(32);
    (void)mem_.read_bytes(kOv, slow_ov.data(), 32);
    // A second request of its own; the first one's OVERLAPPED moves nowhere.
    const Handle second = sync_->create_event(true, false, "");
    constexpr GuestAddr kOv2 = kData + 0x1500, kResult2 = kData + 0x1540, kHandle2 = kData + 0x1580;
    (void)mem_.write_bytes(kOv2, std::vector<Byte>(32, 0).data(), 32);
    put_ptr(kOv2 + (is64() ? 24 : 16), second);
    put_text(kName, "localhost", true);
    ASSERT_EQ(rc32(call("GetAddrInfoExW", {kName, kService, 12, 0, kHints, kResult2, 0, kOv2, 0,
                                           kHandle2})),
              kPending);
    EXPECT_NE(ptr(kHandle2), slow_handle);
    EXPECT_EQ(sync_->wait_for_single_object(second, 5000), WAIT_OBJECT_0);
    EXPECT_EQ(overlapped_result(kOv2), 0u);
    (void)call("FreeAddrInfoExW", {ptr(kResult2)});
    EXPECT_FALSE(signaled(0));
    EXPECT_EQ(overlapped_result(), kInProgress);
    // WSACleanup leaves a pending request alone, and it can still be cancelled.
    EXPECT_EQ(call("WSACleanup", {}), 0u);
    EXPECT_FALSE(signaled(0));
    EXPECT_EQ(overlapped_result(), kInProgress);
    EXPECT_EQ(cancel(), 0u);
    EXPECT_TRUE(signaled(0));
    EXPECT_EQ(overlapped_result(), kCancelled);
}

// before WSAStartup; overresult_*
TEST_P(Ws2AddrInfoExTest, WithoutWinsockNothingIsWritten) {
    ASSERT_EQ(call("WSACleanup", {}), 0u);
    EXPECT_EQ(lookup({.name = "127.0.0.1"}), 10093u);
    EXPECT_EQ(internal(), 0x77u);
    EXPECT_EQ(ptr(kResult), kStale);
    EXPECT_EQ(ptr(kHandle), 0x5678u);
    (void)call("WSASetLastError", {57005});
    EXPECT_EQ(overlapped_result(0), kInvalidArgument);
    for (const u32 value : {0u, 5u, 997u, 0x103u, 11001u, 10036u}) {
        put_ptr(kOv, value);
        EXPECT_EQ(overlapped_result(), value);
    }
    EXPECT_EQ(wsa_error(), 57005u);
}

// ansi, canon_*
TEST_P(Ws2AddrInfoExTest, AnsiFormAndCanonicalNamesOfLiterals) {
    const Call ansi{.overlapped = false, .handle = false, .api = "GetAddrInfoExA"};
    const u32 p = is64() ? 8 : 4;
    EXPECT_EQ(lookup(ansi), 0u);
    expect_loopback();
    for (int extra = 0; extra < 4; ++extra) {
        SCOPED_TRACE(extra);
        Call c = ansi;
        c.name = "127.0.0.1";
        if (extra == 0) c.timeout = std::pair{5, 0};
        c.overlapped = extra == 1;
        c.routine = extra == 2;
        c.handle = extra == 3;
        EXPECT_EQ(lookup(c), kInvalidArgument);
        EXPECT_EQ(ptr(kResult), 0u);
        EXPECT_EQ(internal(), 0x77u);
        EXPECT_EQ(ptr(kHandle), 0x5678u);
    }
    struct Case {
        u32 family;
        const char* name;
        const char* service;
        const char* canonical;
    };
    for (const Case& t : {Case{2, "127.0.0.1", nullptr, "127.0.0.1"},
                          Case{2, "127.0.0.1", "80", "127.0.0.1:80"},
                          Case{2, "127.0.0.1", "0", "127.0.0.1"},
                          Case{2, "127.0.0.1", "http", "127.0.0.1:80"},
                          Case{23, "::1", nullptr, "::1"}, Case{23, "::1", "80", "[::1]:80"},
                          Case{23, "[::1]", nullptr, "::1"},
                          Case{23, "0:0:0:0:0:0:0:1", nullptr, "::1"},
                          Case{23, "fe80::1%3", nullptr, "fe80::1%3"}}) {
        SCOPED_TRACE(::testing::Message() << t.name << " " << (t.service ? t.service : "-"));
        hints(t.family, 1, 0x2);
        for (const char* api : {"GetAddrInfoExA", "GetAddrInfoExW"}) {
            Call c = ansi;
            c.api = api;
            c.name = t.name;
            c.service = t.service;
            ASSERT_EQ(lookup(c), 0u);
            const GuestAddr name = ptr(ptr(kResult) + 16 + p);
            const u32 step = std::string(api).back() == 'W' ? 2 : 1;
            std::string text;
            while (const u8 ch = mem_.read_u8(name + text.size() * step).value()) {
                text.push_back(static_cast<char>(ch));
            }
            EXPECT_EQ(text, t.canonical);
            (void)call("FreeAddrInfoEx", {ptr(kResult)});
        }
    }
}

INSTANTIATE_TEST_SUITE_P(BothBitness, Ws2AddrInfoExTest, ::testing::Bool(),
                         [](const auto& param) { return param.param ? "x64" : "x86"; });

}  // namespace vitreo::winapi::ws2_contract_test
