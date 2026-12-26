/// @file test_ws2_32_async_select.cpp
/// @brief WSAAsyncSelect: argument errors and the FD_* message sequence of a
///        loopback TCP exchange, against Windows 11
///        (tests/oracle_data/wsa_async_select_probe{32,64}.expected).

#include "ws2_loopback_fixture.hpp"
#include "../wine_staples_test_support.hpp"

namespace {

constexpr u64 kHwnd = 0x5000;
constexpr u32 kMsg = 0x0400 + 7;  // WM_USER + 7, as the probe
constexpr u32 FD_READ = 0x01, FD_WRITE = 0x02, FD_OOB = 0x04, FD_ACCEPT = 0x08, FD_CONNECT = 0x10,
              FD_CLOSE = 0x20;

struct Posted {
    u64 hwnd;
    u32 msg;
    u64 socket;
    u32 event;
    u32 error;
};

class Ws2AsyncSelectTest : public Ws2LoopbackTest {
protected:
    void SetUp() override {
        Ws2LoopbackTest::SetUp();
        oracle = vitreo::wine_staples_test::OracleLines::load("wsa_async_select_probe32.expected");
        ASSERT_TRUE(oracle.loaded());
        mgr_.set_window_exists([](u64 hwnd) { return hwnd == kHwnd; });
        mgr_.set_post_message([this](u64 hwnd, u32 msg, u64 wparam, u64 lparam) {
            std::lock_guard<std::mutex> lock(mu);
            posted.push_back({hwnd, msg, wparam, static_cast<u32>(lparam & 0xFFFF),
                              static_cast<u32>((lparam >> 16) & 0xFFFF)});
            return true;
        });
    }
    void TearDown() override {
        mgr_.clear_post_message();
        Ws2LoopbackTest::TearDown();
    }
    /// Wait up to @p ms for @p count messages, then return all of them.
    std::vector<Posted> wait_for(usize count, int ms = 1000) {
        for (int i = 0; i < ms / 10; ++i) {
            {
                std::lock_guard<std::mutex> lock(mu);
                if (posted.size() >= count) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(60));  // nothing more may follow
        std::lock_guard<std::mutex> lock(mu);
        std::vector<Posted> out;
        out.swap(posted);
        return out;
    }
    /// The probe line @p name, whatever section it is in.
    const vitreo::wine_staples_test::OracleLines::Row& row(const std::string& name) {
        for (const auto& r : oracle.rows()) {
            if (r.name == name) return r;
        }
        ADD_FAILURE() << "no probe line " << name;
        return oracle.rows().front();
    }
    void expect_line(const std::string& name, u32 ret) {
        EXPECT_EQ(ret, static_cast<u32>(row(name).hex("ret"))) << name;
        EXPECT_EQ(mgr_.last_error(), static_cast<u32>(row(name).hex("err"))) << name;
    }
    u32 async_select(u64 s, u64 hwnd, u32 msg, u32 events) {
        mgr_.set_last_error(0xDEAD);
        return inv_->call("WSAAsyncSelect", {s, hwnd, msg, events});
    }
    void loopback(GuestAddr at, u16 port) {
        (void)mem_.write_u16(at, 2);
        (void)mem_.write_u16(at + 2, htons(port));
        (void)mem_.write_u32(at + 4, htonl(INADDR_LOOPBACK));
        for (int i = 8; i < 16; ++i) (void)mem_.write_u8(at + static_cast<u64>(i), 0);
    }
    vitreo::wine_staples_test::OracleLines oracle;
    std::mutex mu;
    std::vector<Posted> posted;
};

TEST_F(Ws2AsyncSelectTest, ArgumentErrorsMatchWindows) {
    ExportEntry* e = vitreo::wine_staples_test::find_export(exp_, "WSAAsyncSelect");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->stdcall_bytes, 16);
    EXPECT_EQ(e->ordinal, 101);
    const u32 t = inv_->call("socket", {2u, 1u, 6u});
    ASSERT_GE(t, 0x10000u);
    expect_line("invalid_socket", async_select(0xFFFFFFFFu, kHwnd, kMsg, FD_READ));
    expect_line("bogus_socket", async_select(0x1234, kHwnd, kMsg, FD_READ));
    expect_line("null_hwnd_events", async_select(t, 0, kMsg, FD_READ));
    expect_line("null_hwnd_cancel", async_select(t, 0, 0, 0));
    expect_line("bogus_hwnd_events", async_select(t, 0x123456, kMsg, FD_READ));
    expect_line("bogus_hwnd_cancel", async_select(t, 0x123456, kMsg, 0));
    expect_line("msg0_events", async_select(t, kHwnd, 0, FD_READ));
    expect_line("high_bits", async_select(t, kHwnd, kMsg, 0x80000000u));
    expect_line("all_bits", async_select(t, kHwnd, kMsg, 0x3FF));
    expect_line("over_bits", async_select(t, kHwnd, kMsg, 0x7FF));
    EXPECT_TRUE(wait_for(1, 150).empty()) << "an unconnected stream socket has nothing to post";
    (void)mem_.write_u32(OUT_ADDR, 0);
    mgr_.set_last_error(0xDEAD);
    expect_line("fionbio0_while_selected", inv_->call("ioctlsocket", {t, 0x8004667Eu, OUT_ADDR}));
    expect_line("cancel", async_select(t, kHwnd, 0, 0));
    // ioctlsocket's own last error on success is not this test's contract.
    EXPECT_EQ(inv_->call("ioctlsocket", {t, 0x8004667Eu, OUT_ADDR}),
              static_cast<u32>(row("fionbio0_after_cancel").hex("ret")));
    (void)inv_->call("closesocket", {t});
}

TEST_F(Ws2AsyncSelectTest, BeforeStartupIsNotInitialised) {
    Ws2Manager fresh;
    DllExports exports = create_ws2_thunks(fresh);
    ThunkInvoker inv(mem_, cpu_, exports);
    fresh.set_last_error(0xDEAD);
    EXPECT_EQ(inv.call("WSAAsyncSelect", {1, kHwnd, kMsg, FD_READ}),
              static_cast<u32>(row("pre_startup").hex("ret")));
    EXPECT_EQ(fresh.last_error(), static_cast<u32>(row("pre_startup").hex("err")));
}

TEST_F(Ws2AsyncSelectTest, TcpExchangePostsWhatWindowsPosts) {
    // socket / bind 127.0.0.1:0 / listen
    const u32 lst = inv_->call("socket", {2u, 1u, 6u});
    loopback(ADDR_ADDR, 0);
    ASSERT_EQ(inv_->call("bind", {lst, ADDR_ADDR, 16}), 0u);
    (void)mem_.write_u32(OUT_ADDR, 16);
    ASSERT_EQ(inv_->call("getsockname", {lst, ADDR_ADDR, OUT_ADDR}), 0u);
    ASSERT_EQ(inv_->call("listen", {lst, 4}), 0u);
    ASSERT_EQ(async_select(lst, kHwnd, kMsg, FD_ACCEPT | FD_READ | FD_WRITE | FD_CLOSE), 0u);
    EXPECT_EQ(mgr_.last_error(), 0u);
    EXPECT_TRUE(wait_for(1, 150).empty());  // listener_idle

    const u32 cli = inv_->call("socket", {2u, 1u, 6u});
    ASSERT_EQ(async_select(cli, kHwnd, kMsg, FD_CONNECT | FD_READ | FD_WRITE | FD_CLOSE | FD_OOB), 0u);
    EXPECT_TRUE(wait_for(1, 150).empty());  // client_unconnected
    mgr_.set_last_error(0xDEAD);
    expect_line("client_connect", inv_->call("connect", {cli, ADDR_ADDR, 16}));

    // after_connect: listener FD_ACCEPT; client FD_CONNECT, then FD_WRITE.
    auto m = wait_for(3);
    ASSERT_EQ(m.size(), 3u);
    std::vector<Posted> client, listener;
    for (const Posted& p : m) {
        EXPECT_EQ(p.hwnd, kHwnd);
        EXPECT_EQ(p.msg, kMsg);
        (p.socket == cli ? client : listener).push_back(p);
    }
    ASSERT_EQ(listener.size(), 1u);
    EXPECT_EQ(listener[0].event, FD_ACCEPT);
    ASSERT_EQ(client.size(), 2u);
    EXPECT_EQ(client[0].event, FD_CONNECT);
    EXPECT_EQ(client[0].error, 0u);
    EXPECT_EQ(client[1].event, FD_WRITE);

    // after_accept: the accepted socket inherits the listener's selection
    // and, being connected, is told it can send.
    const u32 acc = inv_->call("accept", {lst, 0, 0});
    ASSERT_GE(acc, 0x10000u);
    m = wait_for(1);
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m[0].socket, acc);
    EXPECT_EQ(m[0].event, FD_WRITE);

    const GuestAddr data = OUT_ADDR + 0x40;
    (void)mem_.write_bytes(data, reinterpret_cast<const u8*>("helloabc"), 8);
    mgr_.set_last_error(0xDEAD);
    expect_line("accepted_recv_empty_nonblocking", inv_->call("recv", {acc, data + 0x20, 64, 0}));
    ASSERT_EQ(inv_->call("send", {cli, data, 5, 0}), 5u);
    m = wait_for(1);  // after_send5
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m[0].socket, acc);
    EXPECT_EQ(m[0].event, FD_READ);
    ASSERT_EQ(inv_->call("send", {cli, data + 5, 3, 0}), 3u);
    EXPECT_TRUE(wait_for(1, 200).empty()) << "FD_READ waits for its re-enabling recv";
    ASSERT_EQ(inv_->call("recv", {acc, data + 0x20, 2, 0}), 2u);
    m = wait_for(1);  // after_recv2: data remains, level-triggered
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m[0].event, FD_READ);
    ASSERT_EQ(inv_->call("recv", {acc, data + 0x20, 64, 0}), 6u);
    EXPECT_TRUE(wait_for(1, 200).empty());  // after_recv_rest

    // A second WSAAsyncSelect on the connected socket posts FD_WRITE again
    // (accepted_back_to_async).
    ASSERT_EQ(async_select(acc, kHwnd, kMsg, FD_READ | FD_CLOSE | FD_WRITE), 0u);
    m = wait_for(1);
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m[0].event, FD_WRITE);

    ASSERT_EQ(inv_->call("shutdown", {cli, 1}), 0u);
    m = wait_for(1);  // after_client_shutdown: graceful close, error 0
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m[0].socket, acc);
    EXPECT_EQ(m[0].event, FD_CLOSE);
    EXPECT_EQ(m[0].error, 0u);

    (void)inv_->call("closesocket", {acc});
    (void)inv_->call("closesocket", {cli});
    (void)inv_->call("closesocket", {lst});
}

}  // namespace
