/// @file test_http_wire.cpp
/// @brief HTTP/1.1 wire syntax and the WinHTTP/WinINet raw-header views.
///
/// Expected strings are the Windows 11 results recorded by
/// tools/oracle_probe/http_request_probe.c (http_request_probe.expected,
/// .wininet.expected): the probe's loopback server sends the response heads
/// below byte for byte.

#include <gtest/gtest.h>

#include "winapi/networking/winhttp/http_bridge.hpp"
#include "winapi/networking/winhttp/http_wire.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo::winapi;
using namespace vitreo::winapi::http_wire;

namespace {

ResponseHead parse(const std::string& text, std::size_t* consumed_out = nullptr) {
    ResponseHead head;
    std::size_t consumed = 0;
    const auto r = parse_response_head(reinterpret_cast<const std::uint8_t*>(text.data()), text.size(), head,
                                       consumed);
    EXPECT_EQ(r, ParseResult::Done) << text;
    if (consumed_out) *consumed_out = consumed;
    return head;
}

// The probe server's /echo head (Content-Length as WinINet's request made it).
const std::string kEchoHead =
    "HTTP/1.1 200 Everything Fine\r\nContent-Type: text/plain; charset=utf-8\r\nX-Multi: one\r\n"
    "X-Multi: two\r\nX-Number: 12345\r\nX-Bad-Number: 12x\r\nX-Empty:\r\n"
    "Last-Modified: Tue, 15 Nov 1994 08:12:31 GMT\r\nContent-Length: 173\r\nConnection: close\r\n\r\n";

}  // namespace

TEST(HttpWire, RawHeadersMatchWinInetAndWinHttp) {
    const auto head = parse(kEchoHead);
    EXPECT_EQ(head.version, "HTTP/1.1");
    EXPECT_EQ(head.status, 200);
    EXPECT_EQ(head.reason, "Everything Fine");
    // wininet raw-crlf (len=234), raw (len=222).
    const std::string inet_crlf =
        "HTTP/1.1 200 Everything Fine\r\nContent-Type: text/plain; charset=utf-8\r\nX-Multi: one\r\n"
        "X-Multi: two\r\nX-Number: 12345\r\nX-Bad-Number: 12x\r\nX-Empty: \r\n"
        "Last-Modified: Tue, 15 Nov 1994 08:12:31 GMT\r\nContent-Length: 173\r\nConnection: close\r\n\r\n";
    EXPECT_EQ(join_raw(raw_response_lines(head, HeaderStyle::WinInet), true), inet_crlf);
    EXPECT_EQ(inet_crlf.size(), 234u);
    EXPECT_EQ(join_raw(raw_response_lines(head, HeaderStyle::WinInet), false).size(), 222u);
    // winhttp raw-crlf: http.h HTTP_HEADER_ID headers first, in id order.
    EXPECT_EQ(join_raw(raw_response_lines(head, HeaderStyle::WinHttp), true),
              "HTTP/1.1 200 Everything Fine\r\nConnection: close\r\nContent-Length: 173\r\n"
              "Content-Type: text/plain; charset=utf-8\r\nLast-Modified: Tue, 15 Nov 1994 08:12:31 GMT\r\n"
              "X-Multi: one\r\nX-Multi: two\r\nX-Number: 12345\r\nX-Bad-Number: 12x\r\nX-Empty: \r\n\r\n");
    // multi-0 / multi-1 / multi-2.
    ASSERT_NE(head.find("x-multi", 0), nullptr);
    EXPECT_EQ(head.find("x-multi", 0)->value, "one");
    EXPECT_EQ(head.find("X-Multi", 1)->value, "two");
    EXPECT_EQ(head.find("X-Multi", 2), nullptr);
    EXPECT_EQ(head.find("X-Empty")->value, "");
}

TEST(HttpWire, FoldsSpacingBareLfAndMissingReason) {
    const auto fold = parse(
        "HTTP/1.1 200 OK\r\nX-Spaced:   a  b  \r\nX-Fold: one\r\n two\r\nX-NoSpace:v\r\n"
        "Content-Length: 2\r\nConnection: close\r\n\r\n");
    EXPECT_EQ(join_raw(raw_response_lines(fold, HeaderStyle::WinInet), true),
              "HTTP/1.1 200 OK\r\nX-Spaced: a  b\r\nX-Fold: one\r\nX-NoSpace: v\r\nContent-Length: 2\r\n"
              "Connection: close\r\n\r\n");
    EXPECT_EQ(join_raw(raw_response_lines(fold, HeaderStyle::WinHttp), true),
              "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\nX-Spaced: a  b\r\n"
              "X-Fold: one   two\r\nX-NoSpace: v\r\n\r\n");

    std::size_t consumed = 0;
    const std::string lf = "HTTP/1.1 200 OK\nX-Lf: 1\nContent-Length: 2\nConnection: close\n\nok";
    const auto lf_head = parse(lf, &consumed);
    EXPECT_EQ(consumed, lf.size() - 2);
    EXPECT_EQ(join_raw(raw_response_lines(lf_head, HeaderStyle::WinInet), true),
              "HTTP/1.1 200 OK\r\nX-Lf: 1\r\nContent-Length: 2\r\nConnection: close\r\n\r\n");

    const auto noreason = parse("HTTP/1.1 200\r\nContent-Length: 2\r\nConnection: close\r\n\r\n");
    EXPECT_EQ(noreason.reason, "");
    EXPECT_EQ(status_line(noreason), "HTTP/1.1 200 ");

    const auto http10 = parse("HTTP/1.0 200 OK\r\nX-V: 1\r\n\r\n");
    EXPECT_EQ(http10.version, "HTTP/1.0");
    const auto framing = response_framing("GET", http10);
    ASSERT_TRUE(framing);
    EXPECT_EQ(framing->kind, BodyKind::UntilClose);
    EXPECT_FALSE(framing->keep_alive);
}

TEST(HttpWire, IncompleteAndMalformedHeads) {
    ResponseHead head;
    std::size_t consumed = 0;
    const std::string partial = "HTTP/1.1 200 OK\r\nX: 1\r\n";
    EXPECT_EQ(parse_response_head(reinterpret_cast<const std::uint8_t*>(partial.data()), partial.size(), head,
                                  consumed),
              ParseResult::NeedMore);
    const std::string bad = "HTTX/1.1 200 OK\r\n\r\n";
    EXPECT_EQ(parse_response_head(reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size(), head, consumed),
              ParseResult::Error);
    const std::string code = "HTTP/1.1 2x0 OK\r\n\r\n";
    EXPECT_EQ(parse_response_head(reinterpret_cast<const std::uint8_t*>(code.data()), code.size(), head, consumed),
              ParseResult::Error);
}

TEST(HttpWire, BodyFraming) {
    auto framing = [](const char* method, const std::string& text) {
        return response_framing(method, parse(text));
    };
    EXPECT_EQ(framing("HEAD", "HTTP/1.1 200 OK\r\nContent-Length: 94\r\n\r\n")->kind, BodyKind::None);
    EXPECT_EQ(framing("GET", "HTTP/1.1 204 No Content\r\n\r\n")->kind, BodyKind::None);
    EXPECT_EQ(framing("GET", "HTTP/1.1 304 Not Modified\r\nContent-Length: 5\r\n\r\n")->kind, BodyKind::None);
    const auto chunked = framing("GET", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nTransfer-Encoding: gzip, chunked\r\n\r\n");
    EXPECT_EQ(chunked->kind, BodyKind::Chunked);
    EXPECT_TRUE(chunked->keep_alive);
    EXPECT_EQ(framing("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n")->kind, BodyKind::UntilClose);
    const auto length = framing("GET", "HTTP/1.1 200 OK\r\nContent-Length: 10, 10\r\n\r\n");
    EXPECT_EQ(length->kind, BodyKind::Length);
    EXPECT_EQ(length->length, 10u);
    EXPECT_FALSE(framing("GET", "HTTP/1.1 200 OK\r\nContent-Length: 10\r\nContent-Length: 11\r\n\r\n"));
    EXPECT_FALSE(framing("GET", "HTTP/1.1 200 OK\r\nContent-Length: 1x\r\n\r\n"));
    EXPECT_FALSE(framing("GET", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\n")->keep_alive);
    EXPECT_TRUE(framing("GET", "HTTP/1.0 200 OK\r\nContent-Length: 5\r\nConnection: Keep-Alive\r\n\r\n")->keep_alive);
    EXPECT_FALSE(framing("GET", "HTTP/1.0 200 OK\r\nContent-Length: 5\r\n\r\n")->keep_alive);
}

TEST(HttpWire, ChunkedDecodingAcrossEveryByteBoundary) {
    // The probe server's /chunked body: body="hello world", trailer hidden.
    const std::string body = "5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\nX-Trailer: t\r\n\r\nNEXT";
    ChunkedDecoder whole;
    std::vector<std::uint8_t> out;
    std::size_t used = 0;
    EXPECT_EQ(whole.feed(reinterpret_cast<const std::uint8_t*>(body.data()), body.size(), used, out),
              ChunkedDecoder::Result::Done);
    EXPECT_EQ(std::string(out.begin(), out.end()), "hello world");
    EXPECT_EQ(used, body.size() - 4);  // "NEXT" is not part of the body

    ChunkedDecoder bytewise;
    out.clear();
    std::size_t total = 0;
    ChunkedDecoder::Result r = ChunkedDecoder::Result::NeedMore;
    for (std::size_t i = 0; i < body.size() && r == ChunkedDecoder::Result::NeedMore; ++i) {
        r = bytewise.feed(reinterpret_cast<const std::uint8_t*>(body.data()) + i, 1, used, out);
        total += used;
    }
    EXPECT_EQ(r, ChunkedDecoder::Result::Done);
    EXPECT_EQ(std::string(out.begin(), out.end()), "hello world");
    EXPECT_EQ(total, body.size() - 4);

    ChunkedDecoder bad;
    const std::string junk = "zz\r\n";
    EXPECT_EQ(bad.feed(reinterpret_cast<const std::uint8_t*>(junk.data()), junk.size(), used, out),
              ChunkedDecoder::Result::Error);
}

TEST(HttpWire, UrlsAndRedirectTargets) {
    const auto url = parse_url("http://127.0.0.1:50005/wire?h");
    ASSERT_TRUE(url);
    EXPECT_FALSE(url->tls);
    EXPECT_EQ(url->host, "127.0.0.1");
    EXPECT_EQ(url->port, 50005);
    EXPECT_EQ(url->target, "/wire?h");
    const auto v6 = parse_url("https://[::1]/");
    ASSERT_TRUE(v6);
    EXPECT_EQ(v6->host, "::1");
    EXPECT_EQ(v6->port, 443);
    EXPECT_EQ(parse_url("https://user:pw@example.com")->target, "/");
    EXPECT_FALSE(parse_url("ftp://example.com/"));
    EXPECT_FALSE(parse_url("http://example.com:99999/"));

    // Location "/wire" from the probe's /r30x responses; github.com's
    // absolute http -> https redirect; RFC 3986 section 5.4 references.
    EXPECT_EQ(*resolve_location("http://127.0.0.1:50005/r302", "/wire"), "http://127.0.0.1:50005/wire");
    EXPECT_EQ(*resolve_location("http://github.com/", "https://github.com/"), "https://github.com/");
    EXPECT_EQ(*resolve_location("http://a/b/c/d;p?q", "g"), "http://a/b/c/g");
    EXPECT_EQ(*resolve_location("http://a/b/c/d;p?q", "../g"), "http://a/b/g");
    EXPECT_EQ(*resolve_location("http://a/b/c/d;p?q", "../../../g"), "http://a/g");
    EXPECT_EQ(*resolve_location("http://a/b/c/d;p?q", "?y"), "http://a/b/c/d;p?y");
    EXPECT_EQ(*resolve_location("http://a/b/c/d;p?q", "//g/x"), "http://g/x");
    EXPECT_EQ(*resolve_location("http://a/b/c/d;p?q", "./g#frag"), "http://a/b/c/g");
    EXPECT_FALSE(resolve_location("http://a/b", "mailto:x@y"));
}

TEST(HttpWire, HeaderIdsComeFromHttpH) {
    EXPECT_EQ(request_header_id("Cache-Control"), 0);
    EXPECT_EQ(request_header_id("connection"), 1);
    EXPECT_EQ(request_header_id("Content-Length"), 11);
    EXPECT_EQ(request_header_id("Last-Modified"), 19);
    EXPECT_EQ(request_header_id("Accept"), 20);
    EXPECT_EQ(request_header_id("Host"), 28);
    EXPECT_EQ(request_header_id("User-Agent"), 40);
    EXPECT_EQ(response_header_id("Accept-Ranges"), 20);
    EXPECT_EQ(response_header_id("WWW-Authenticate"), 29);
    EXPECT_EQ(response_header_id("User-Agent"), -1);
    EXPECT_EQ(request_header_id("X-Z"), -1);
}

// --- HttpStream over a loopback server ----------------------------------------

namespace {

struct Loopback {
    int listener = -1;
    std::uint16_t port = 0;
    std::atomic<int> accepted{0};
    std::vector<std::string> requests;  // request heads, in arrival order
    std::thread thread;

    explicit Loopback(std::vector<std::string> responses) {
        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        socklen_t len = sizeof(addr);
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len);
        port = ntohs(addr.sin_port);
        ::listen(listener, 4);
        thread = std::thread([this, responses] {
            std::size_t next = 0;
            while (next < responses.size()) {
                const int c = ::accept(listener, nullptr, nullptr);
                if (c < 0) return;
                ++accepted;
                std::string buf;
                // Serve requests on this connection until the client closes.
                while (next < responses.size()) {
                    std::size_t end;
                    while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
                        char tmp[4096];
                        const ssize_t n = ::recv(c, tmp, sizeof(tmp), 0);
                        if (n <= 0) { ::close(c); goto next_connection; }
                        buf.append(tmp, static_cast<std::size_t>(n));
                    }
                    requests.push_back(buf.substr(0, end + 4));
                    buf.erase(0, end + 4);
                    const std::string& response = responses[next++];
                    ::send(c, response.data(), response.size(), 0);
                }
                ::close(c);
            next_connection:;
            }
        });
    }
    ~Loopback() {
        ::shutdown(listener, SHUT_RDWR);
        ::close(listener);
        if (thread.joinable()) thread.join();
    }
};

std::string read_all(HttpStream& stream) {
    std::string out;
    char buf[64];
    for (;;) {
        const int n = stream.read(buf, sizeof(buf), 5000);
        if (n <= 0) break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

}  // namespace

TEST(HttpStreamTransport, SendsHeadersVerbatimAndReusesTheConnection) {
    Loopback server({
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nX-Multi: one\r\nX-Multi: two\r\n\r\n"
        "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n",
        "HTTP/1.1 201 Made\r\nContent-Length: 3\r\n\r\nabc",
    });
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port);
    {
        HttpStream first;
        ASSERT_TRUE(first.start("GET", base + "/one?x=1",
                                {{"X-D", "1"}, {"X-D", "2"}, {"Host", "127.0.0.1"}}, {}));
        ASSERT_TRUE(first.wait_headers(5000));
        EXPECT_EQ(first.status_code(), 200);
        EXPECT_EQ(first.response_head().find("X-Multi", 1)->value, "two");
        EXPECT_EQ(first.content_length(), -1);
        EXPECT_EQ(read_all(first), "hello world");
    }
    {
        HttpStream second;
        ASSERT_TRUE(second.start("POST", base + "/two", {{"Content-Length", "4"}}, {'b', 'o', 'd', 'y'}));
        ASSERT_TRUE(second.wait_headers(5000));
        EXPECT_EQ(second.status_code(), 201);
        EXPECT_EQ(second.response_head().reason, "Made");
        EXPECT_EQ(second.content_length(), 3);
        EXPECT_EQ(read_all(second), "abc");
    }
    ASSERT_EQ(server.requests.size(), 2u);
    // Repeated names stay separate lines; nothing is added.
    EXPECT_EQ(server.requests[0], "GET /one?x=1 HTTP/1.1\r\nX-D: 1\r\nX-D: 2\r\nHost: 127.0.0.1\r\n\r\n");
    EXPECT_EQ(server.requests[1], "POST /two HTTP/1.1\r\nContent-Length: 4\r\n\r\n");
    EXPECT_EQ(server.accepted.load(), 1);  // keep-alive: one connection for both
}

TEST(HttpStreamTransport, TruncatedBodyAndRefusedConnectionAreErrors) {
    Loopback server({"HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\n0123456789"});
    {
        HttpStream stream;
        ASSERT_TRUE(stream.start("GET", "http://127.0.0.1:" + std::to_string(server.port) + "/reset", {}, {}));
        ASSERT_TRUE(stream.wait_headers(5000));
        char buf[200];
        int total = 0, n = 0;
        while ((n = stream.read(buf, sizeof(buf), 5000)) > 0) total += n;
        EXPECT_EQ(total, 10);
        EXPECT_LT(n, 0);
        EXPECT_EQ(stream.error_code(), -1005);  // connection lost
    }
    // A port nobody listens on.
    const int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(probe, reinterpret_cast<sockaddr*>(&addr), &len);
    const int dead = ntohs(addr.sin_port);
    ::close(probe);
    HttpStream refused;
    ASSERT_TRUE(refused.start("GET", "http://127.0.0.1:" + std::to_string(dead) + "/", {}, {}));
    EXPECT_FALSE(refused.wait_headers(10000));
    EXPECT_EQ(refused.error_code(), -1004);  // cannot connect
    EXPECT_FALSE(HttpStream().start("GET", "notaurl", {}, {}));
}
