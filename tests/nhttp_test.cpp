// Tests for nhttp.hpp, using GoogleTest. See "Build and test" in the README.
#include "nhttp.hpp"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <concepts>
#include <cstdlib>
#include <format>
#include <thread>

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// One accepted connection, on the server side
class Connection {
public:
    explicit Connection(int fd) : fd_(fd) {
        const timeval timeout{.tv_sec = 10, .tv_usec = 0};  // so that a failing test ends
        setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    }
    ~Connection() { close(fd_); }
    Connection(const Connection&) = delete;

    // Head and body of the request
    std::string read_request() {
        std::string request;
        std::size_t end = std::string::npos;
        while ((end = request.find("\r\n\r\n")) == std::string::npos)
            if (!read_some(request)) return request;
        const std::string name = "\r\nContent-Length: ";
        const std::size_t at = request.find(name);
        const std::size_t length = at < end ? std::stoul(request.substr(at + name.size())) : 0;
        while (request.size() < end + 4 + length)
            if (!read_some(request)) return request;
        return request;
    }
    void send(std::string_view text) { ::send(fd_, text.data(), text.size(), MSG_NOSIGNAL); }
    // True if the client closes the connection, false if it is still open after 10 seconds
    bool wait_for_close() {
        char byte;
        return recv(fd_, &byte, 1, 0) == 0 || errno == ECONNRESET;
    }

private:
    bool read_some(std::string& out) {
        char buffer[65536];
        const ssize_t n = recv(fd_, buffer, sizeof buffer, 0);
        if (n > 0) out.append(buffer, static_cast<std::size_t>(n));
        return n > 0;
    }
    int fd_;
};

// Accepts connections on a free local port and passes them to the handler one by one, on another thread
class Server {
public:
    explicit Server(std::function<void(Connection&)> handler) : fd_(socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof address;
        bind(fd_, reinterpret_cast<sockaddr*>(&address), size);
        listen(fd_, 1);
        getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &size);
        url = std::format("http://127.0.0.1:{}/v1", ntohs(address.sin_port));
        thread_ = std::thread([this, handler = std::move(handler)] {
            for (int client; (client = accept(fd_, nullptr, nullptr)) >= 0;) {
                Connection connection(client);
                handler(connection);
            }
        });
    }
    ~Server() { join(); }
    void join() {
        if (!thread_.joinable()) return;
        shutdown(fd_, SHUT_RDWR);  // ends accept()
        thread_.join();
        close(fd_);
    }

    std::string url;

private:
    int fd_;
    std::thread thread_;
};

// Reads the request, then sends the text and closes the connection
std::function<void(Connection&)> reply(std::string text) {
    return [text](Connection& c) {
        c.read_request();
        c.send(text);
    };
}

const std::string sse_head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n\r\n";

using Events = std::vector<std::string>;
// Adds the data of each event, or each piece of a body
auto append_to(Events& events) {
    return [&events](const auto& received) {
        if constexpr (std::same_as<decltype(received), const nhttp::Event&>) events.push_back(received.data);
        else events.emplace_back(received);
        return true;
    };
}

// ── post_json ──
TEST(PostJson, SendsRequestAndReturnsResponse) {
    std::string request;
    Server server([&](Connection& c) {
        request = c.read_request();
        c.send("HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\n{\"ok\":true}");
    });
    const auto response = nhttp::post_json(server.url, R"({"q":"é"})", {.headers = {{"Authorization", "Bearer k"}}});
    server.join();
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, R"({"ok":true})");
    EXPECT_TRUE(request.starts_with("POST /v1 HTTP/1.1\r\n")) << request;
    EXPECT_TRUE(request.contains("\r\nContent-Type: application/json\r\n")) << request;
    EXPECT_TRUE(request.contains("\r\nAuthorization: Bearer k\r\n")) << request;
    EXPECT_TRUE(request.ends_with("\r\n\r\n{\"q\":\"é\"}")) << request;
}

TEST(PostJson, SendsEmptyAndLargeBodies) {
    for (const std::size_t size : {0uz, 5'000'000uz}) {
        std::string request;
        Server server([&](Connection& c) {
            request = c.read_request();
            c.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        });
        const std::string body(size, 'x');
        const auto response = nhttp::post_json(server.url, body);
        server.join();
        ASSERT_TRUE(response) << response.error().message;
        EXPECT_TRUE(request.substr(request.find("\r\n\r\n") + 4) == body);
        EXPECT_FALSE(request.contains("100-continue"));
    }
}

TEST(PostJson, HttpErrorIsAResponse) {
    Server server(reply("HTTP/1.1 429 Too Many Requests\r\nContent-Length: 4\r\n\r\nslow"));
    const auto response = nhttp::post_json(server.url, "{}");
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->status, 429);
    EXPECT_EQ(response->body, "slow");
}

TEST(PostJson, DoesNotFollowRedirects) {
    Server server(reply("HTTP/1.1 307 Moved\r\nLocation: http://127.0.0.1:1/\r\nContent-Length: 0\r\n\r\n"));
    const auto response = nhttp::post_json(server.url, "{}");
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->status, 307);
}

TEST(PostJson, ReportsFailures) {
    std::string url;
    {
        Server server([](Connection&) {});
        url = server.url;
    }
    const auto refused = nhttp::post_json(url, "{}");  // nothing listens there any more
    ASSERT_FALSE(refused);
    EXPECT_FALSE(refused.error().message.empty());

    EXPECT_FALSE(nhttp::post_json("", "{}"));
    EXPECT_FALSE(nhttp::post_json("file:///etc/hostname", "{}"));

    Server server(reply("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\ncut off"));
    EXPECT_FALSE(nhttp::post_json(server.url, "{}"));
}

TEST(PostJson, RejectsHeaderInjection) {
    const std::string url = "http://127.0.0.1:1/";
    for (const std::string& value : {std::string("a\r\nX-Evil: 1"), std::string("a\nb"), std::string("a\0b", 3)}) {
        const auto response = nhttp::post_json(url, "{}", {.headers = {{"X-Key", value}}});
        ASSERT_FALSE(response);
        EXPECT_EQ(response.error().message, "header contains a line break or a null character");
    }
}

TEST(PostJson, StopsWhileWaiting) {
    Server server([](Connection& c) {
        c.read_request();
        EXPECT_TRUE(c.wait_for_close());
    });
    std::stop_source source;
    std::jthread stopper([&] {
        std::this_thread::sleep_for(100ms);
        source.request_stop();
    });
    const auto start = Clock::now();
    const auto response = nhttp::post_json(server.url, "{}", {.stop = source.get_token()});
    ASSERT_FALSE(response);
    EXPECT_EQ(response.error().message, "stopped");
    EXPECT_LT(Clock::now() - start, 3s);
}

TEST(PostJson, TimesOutWhenIdle) {
    Server server([](Connection& c) {
        c.read_request();
        c.wait_for_close();
    });
    const auto start = Clock::now();
    EXPECT_FALSE(nhttp::post_json(server.url, "{}", {.idle_timeout = 1s}));
    EXPECT_LT(Clock::now() - start, 5s);
}

TEST(PostJson, LimitsTheSize) {
    const std::string text = "HTTP/1.1 200 OK\r\n\r\n" + std::string(100'000, 'x');
    for (const std::size_t limit : {0uz, 100'000uz}) {
        Server server(reply(text));
        const auto response = nhttp::post_json(server.url, "{}", {.max_size = limit});
        ASSERT_TRUE(response) << response.error().message;
        EXPECT_EQ(response->body.size(), 100'000);
    }
    Server server(reply(text));
    const auto response = nhttp::post_json(server.url, "{}", {.max_size = 99'999});
    ASSERT_FALSE(response);
    EXPECT_EQ(response.error().message, "response is larger than max_size");
}

TEST(PostJson, TimesOutInTotal) {
    // Something arrives all the time, so idle_timeout does not end it
    const auto drip = [](Connection& c) {
        c.read_request();
        c.send("HTTP/1.1 200 OK\r\n\r\n");
        for (int i = 0; i < 50; ++i) {
            c.send("x");
            std::this_thread::sleep_for(100ms);
        }
    };
    Server server(drip);
    const auto start = Clock::now();
    EXPECT_FALSE(nhttp::post_json(server.url, "{}", {.total_timeout = 1s}));
    EXPECT_LT(Clock::now() - start, 3s);
}

// ── get, request ──

// The request that the server receives, answered with an empty response
template <class Send>
std::string sent_by(Send send) {
    std::string request;
    Server server([&](Connection& c) {
        request = c.read_request();
        c.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    });
    const auto response = send(server.url);
    server.join();
    EXPECT_TRUE(response) << response.error().message;
    return request;
}

TEST(Request, Get) {
    const std::string request =
        sent_by([](auto& url) { return nhttp::get(url, {.headers = {{"X-Key", "k"}, {"X-Empty", ""}}}); });
    EXPECT_TRUE(request.contains("\r\nX-Empty:\r\n")) << request;
    EXPECT_TRUE(request.starts_with("GET /v1 HTTP/1.1\r\n")) << request;
    EXPECT_TRUE(request.contains("\r\nX-Key: k\r\n")) << request;
    EXPECT_FALSE(request.contains("Content-")) << request;

    Server server(reply("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"));
    EXPECT_EQ(nhttp::get(server.url).value_or(nhttp::HttpResponse{}).body, "hello");
}

TEST(Request, OtherMethods) {
    const std::string put = sent_by([](auto& url) { return nhttp::request("PUT", url, "{}"); });
    EXPECT_TRUE(put.starts_with("PUT /v1 ")) << put;
    EXPECT_FALSE(put.contains("Content-Type")) << put;  // only post_json and post_sse_stream assume JSON
    EXPECT_TRUE(put.ends_with("\r\n\r\n{}")) << put;

    const std::string del = sent_by([](auto& url) { return nhttp::request("DELETE", url); });
    EXPECT_TRUE(del.starts_with("DELETE /v1 ")) << del;
    EXPECT_FALSE(del.contains("Content-Type")) << del;

    const std::string get = sent_by([](auto& url) { return nhttp::request("GET", url, "{}"); });
    EXPECT_TRUE(get.starts_with("GET /v1 ")) << get;
    EXPECT_TRUE(get.ends_with("\r\n\r\n{}")) << get;
}

TEST(Request, ContentTypeIsSetInTheHeaders) {
    const nhttp::Options options{.headers = {{"content-type", "text/plain"}}};
    for (const std::string& request : {sent_by([&](auto& url) { return nhttp::request("POST", url, "a", options); }),
                                       sent_by([&](auto& url) { return nhttp::post_json(url, "a", options); })}) {
        EXPECT_TRUE(request.contains("\r\ncontent-type: text/plain\r\n")) << request;
        EXPECT_FALSE(request.contains("Content-Type")) << request;
    }
}

TEST(Request, HeadDoesNotWaitForABody) {
    std::string request;
    Server server([&](Connection& c) {
        request = c.read_request();
        c.send("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n");
        c.wait_for_close();
    });
    const auto response = nhttp::request("HEAD", server.url);
    server.join();
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_TRUE(request.starts_with("HEAD /v1 ")) << request;
    EXPECT_EQ(response->header("content-length"), "5");
    EXPECT_EQ(response->body, "");
}

TEST(Request, RejectsInvalidMethods) {
    for (const std::string method : {"", "get", "GET /x HTTP/1.1\r\nX-Evil: 1\r\n"}) {
        const auto response = nhttp::request(method, "http://127.0.0.1:1/");
        ASSERT_FALSE(response);
        EXPECT_EQ(response.error().message, "method must be in upper case, such as GET");
    }
}

TEST(Redirect, OnlyFollowedForGetAndHeadWhenAsked) {
    Server server(reply("HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n"));
    EXPECT_EQ(nhttp::get(server.url).value_or(nhttp::HttpResponse{}).status, 302);
    for (const std::string method : {"POST", "PUT", "DELETE"})
        EXPECT_EQ(nhttp::request(method, server.url, "", {.max_redirects = 5}).value_or(nhttp::HttpResponse{}).status,
                  302);
    EXPECT_EQ(nhttp::request("GET", server.url, "{}", {.max_redirects = 5}).value_or(nhttp::HttpResponse{}).status,
              302);
    for (const std::string method : {"GET", "HEAD"}) {
        const auto response = nhttp::request(method, server.url, "", {.max_redirects = 5});
        ASSERT_FALSE(response);
        EXPECT_EQ(response.error().message, "too many redirects");
    }
}

TEST(Redirect, KeepsHeadersOnTheSameHost) {
    for (const int status : {301, 302, 303, 307, 308}) {
        std::vector<std::string> requests;
        Server server([&](Connection& c) {
            requests.push_back(c.read_request());
            if (requests.size() == 1) c.send(std::format("HTTP/1.1 {} X\r\nLocation: ../b c?q=1#top\r\n\r\n", status));
            else c.send("HTTP/1.1 200 OK\r\n\r\nend");
        });
        const auto response =
            nhttp::get(server.url + "/dir/a", {.headers = {{"x-api-key", "secret"}}, .max_redirects = 1});
        server.join();
        ASSERT_TRUE(response) << response.error().message;
        EXPECT_EQ(response->body, "end");
        ASSERT_EQ(requests.size(), 2);
        EXPECT_TRUE(requests[1].starts_with("GET /v1/b%20c?q=1 HTTP/1.1\r\n")) << requests[1];
        EXPECT_TRUE(requests[1].contains("\r\nx-api-key: secret\r\n")) << requests[1];
    }
}

TEST(Redirect, DropsSecretsForAnotherHost) {
    std::string request;
    Server other([&](Connection& c) {
        request = c.read_request();
        c.send("HTTP/1.1 200 OK\r\n\r\nother");
    });
    Server server(reply("HTTP/1.1 302 Found\r\nLocation: " + other.url + "\r\n\r\n"));
    const auto response = nhttp::get(server.url, {.headers = {{"Authorization", "Bearer secret"},
                                                              {"x-api-key", "secret"},
                                                              {"Cookie", "secret"},
                                                              {"user-agent", "me"}},
                                                  .max_redirects = 1});
    other.join();
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->body, "other");
    EXPECT_FALSE(request.contains("secret")) << request;
    EXPECT_TRUE(request.contains("\r\nuser-agent: me\r\n")) << request;
}

TEST(Redirect, CountsTowardsTheTotalTime) {
    Server server([](Connection& c) {
        c.read_request();
        std::this_thread::sleep_for(700ms);
        c.send("HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n");
    });
    const auto start = Clock::now();
    EXPECT_FALSE(nhttp::get(server.url, {.total_timeout = 1s, .max_redirects = 100}));
    EXPECT_LT(Clock::now() - start, 4s);
}

TEST(Redirect, RejectsOtherProtocols) {
    Server server(reply("HTTP/1.1 302 Found\r\nLocation: file:///etc/hostname\r\n\r\n"));
    EXPECT_FALSE(nhttp::get(server.url, {.max_redirects = 1}));
}

TEST(Compression, IsUndone) {
    const char gzip[] =  // 1000 times "x"
        "\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\xab\xa8\x18\x05\xa3\x60\x14\x0c\x77\x00\x00\xe6\xc9\x41\x3b\xe8\x03"
        "\x00\x00";
    std::string request;
    Server server([&](Connection& c) {
        request = c.read_request();
        c.send("HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\n\r\n" + std::string(gzip, sizeof gzip - 1));
    });
    const auto response = nhttp::get(server.url);
    const auto too_large = nhttp::get(server.url, {.max_size = 999});  // counts the bytes after decompression
    server.join();
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->body, std::string(1000, 'x'));
    EXPECT_TRUE(request.contains("\r\nAccept-Encoding: ")) << request;
    ASSERT_FALSE(too_large);
    EXPECT_EQ(too_large.error().message, "response is larger than max_size");
}

TEST(UrlEncode, EncodesEverythingButUnreservedCharacters) {
    EXPECT_EQ(nhttp::url_encode(""), "");
    EXPECT_EQ(nhttp::url_encode("AZaz09-._~"), "AZaz09-._~");
    EXPECT_EQ(nhttp::url_encode("a b&c=d/e?f+g%"), "a%20b%26c%3Dd%2Fe%3Ff%2Bg%25");
    EXPECT_EQ(nhttp::url_encode("é€"), "%C3%A9%E2%82%AC");
    EXPECT_EQ(nhttp::url_encode(std::string_view("\0\n", 2)), "%00%0A");
}

TEST(Response, Headers) {
    // The headers of the interim 103 response are not part of the result
    Server server(
        reply("HTTP/1.1 103 Early Hints\r\nX-Early: 1\r\n\r\n"
              "HTTP/1.1 429 Too Many Requests\r\nRetry-After:  20 \r\nX-Empty:\r\n"
              "Set-Cookie: a\r\nSet-Cookie: b\r\nContent-Length: 0\r\n\r\n"));
    const auto response = nhttp::get(server.url);
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->header("retry-after"), "20");
    EXPECT_EQ(response->header("X-Empty"), "");
    EXPECT_EQ(response->header("Set-Cookie"), "a");
    EXPECT_EQ(response->header("X-Early"), std::nullopt);
    EXPECT_EQ(response->headers.size(), 5);
}

// ── Errors ──
TEST(Error, Kinds) {
    using enum nhttp::ErrorKind;
    const auto kind = [](const nhttp::Result& result) { return result ? other : result.error().kind; };
    const std::string closed = [] { return Server([](Connection&) {}).url; }();

    EXPECT_EQ(kind(nhttp::request("get", closed)), invalid_request);
    EXPECT_EQ(kind(nhttp::get(closed, {.headers = {{"X", "\n"}}})), invalid_request);
    EXPECT_EQ(kind(nhttp::get("")), invalid_request);
    EXPECT_EQ(kind(nhttp::get("file:///etc/hostname")), invalid_request);
    EXPECT_EQ(kind(nhttp::get(closed)), connection);
    EXPECT_EQ(kind(nhttp::get("http://host.invalid./")), connection);

    std::stop_source source;
    source.request_stop();
    EXPECT_EQ(kind(nhttp::get(closed, {.stop = source.get_token()})), stopped);

    const auto kind_for = [&](const std::string& answer, const nhttp::Options& options = {}) {
        Server server(reply(answer));
        return kind(nhttp::get(server.url, options));
    };
    EXPECT_EQ(kind_for(""), transfer);
    EXPECT_EQ(kind_for("HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\ncut"), transfer);
    EXPECT_EQ(kind_for("HTTP/1.1 200 OK\r\n\r\nlong", {.max_size = 3}), too_large);
    const std::string moved = "HTTP/1.1 302 Found\r\nContent-Length: 0\r\nLocation: ";
    EXPECT_EQ(kind_for(moved + "/\r\n\r\n", {.max_redirects = 1}), redirect);
    EXPECT_EQ(kind_for(moved + "file:///etc/hostname\r\n\r\n", {.max_redirects = 1}), redirect);

    Server silent([](Connection& c) {
        c.read_request();
        c.wait_for_close();
    });
    EXPECT_EQ(kind(nhttp::get(silent.url, {.total_timeout = 1s})), timeout);
}

// ── post_sse_stream ──
TEST(PostSseStream, DeliversEventsAsTheyArrive) {
    std::string request;
    std::atomic<int> received = 0;
    Server server([&](Connection& c) {
        request = c.read_request();
        c.send(sse_head + "data: {\"a\":");
        std::this_thread::sleep_for(50ms);
        c.send("1}\n\nda");
        // The second event is only sent after the first one has reached the callback
        for (int i = 0; i < 500 && received == 0; ++i) std::this_thread::sleep_for(10ms);
        EXPECT_EQ(received, 1);
        c.send("ta: [DONE]\n\n");
    });
    Events events;
    const auto response = nhttp::post_sse_stream(server.url, "{}", [&](const nhttp::Event& event) {
        events.push_back(event.data);
        ++received;
        return true;
    });
    server.join();
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "");
    EXPECT_EQ(events, (Events{R"({"a":1})", "[DONE]"}));
    EXPECT_TRUE(request.contains("\r\nAccept: text/event-stream\r\n")) << request;
    EXPECT_FALSE(request.contains("Accept-Encoding")) << request;
}

TEST(PostSseStream, CallbackStopsTheTransfer) {
    Server server([](Connection& c) {
        c.read_request();
        c.send(sse_head + "data: 1\n\ndata: 2\n\ndata: 3\n\n");
        EXPECT_TRUE(c.wait_for_close());  // the server would keep the stream open
    });
    Events events;
    const auto start = Clock::now();
    const auto response = nhttp::post_sse_stream(server.url, "{}", [&](const nhttp::Event& event) {
        events.push_back(event.data);
        return event.data != "2";
    });
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->header("Content-Type"), "text/event-stream; charset=utf-8");
    EXPECT_EQ(events, (Events{"1", "2"}));
    EXPECT_LT(Clock::now() - start, 1s);
}

TEST(PostSseStream, StopTokenEndsTheStream) {
    Server server([](Connection& c) {
        c.read_request();
        c.send(sse_head + "data: 1\n\n");
        EXPECT_TRUE(c.wait_for_close());
    });
    std::stop_source source;
    const auto start = Clock::now();
    const auto response = nhttp::post_sse_stream(server.url, "{}",
                                                 [&](const nhttp::Event&) {
                                                     source.request_stop();
                                                     return true;
                                                 },
                                                 {.stop = source.get_token()});
    ASSERT_FALSE(response);
    EXPECT_EQ(response.error().message, "stopped");
    EXPECT_LT(Clock::now() - start, 3s);
}

TEST(PostSseStream, OtherResponsesGoToTheBody) {
    for (const std::string head : {"401 Unauthorized\r\nContent-Type: text/event-stream",
                                   "200 OK\r\nContent-Type: application/json", "200 OK"}) {
        Server server(reply("HTTP/1.1 " + head + "\r\n\r\ndata: x\n\n"));
        Events events;
        const auto response = nhttp::post_sse_stream(server.url, "{}", append_to(events));
        ASSERT_TRUE(response) << response.error().message;
        EXPECT_EQ(response->body, "data: x\n\n") << head;
        EXPECT_EQ(events, Events{}) << head;
    }
}

TEST(PostSseStream, LimitsTheSizeOfOneEvent) {
    std::string many;
    for (int i = 0; i < 1000; ++i) many += "data: 0123456789\n\n";
    Server small(reply(sse_head + many));
    Events events;
    EXPECT_TRUE(nhttp::post_sse_stream(small.url, "{}", append_to(events), {.max_size = 100}));
    EXPECT_EQ(events.size(), 1000);

    for (const std::string& text : {"data: " + std::string(1000, 'x'), many + many}) {
        std::string one_event = text;
        for (std::size_t at; (at = one_event.find("\n\n")) != std::string::npos;) one_event.erase(at, 1);
        Server large(reply(sse_head + one_event));
        const auto response = nhttp::post_sse_stream(large.url, "{}", append_to(events), {.max_size = 100});
        ASSERT_FALSE(response);
        EXPECT_EQ(response.error().message, "response is larger than max_size");
    }
}

TEST(PostSseStream, ReportsABrokenStream) {
    Server server(
        reply("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
              "9\r\ndata: 1\n\n\r\n"));  // without the last chunk
    Events events;
    EXPECT_FALSE(nhttp::post_sse_stream(server.url, "{}", append_to(events)));
    EXPECT_EQ(events, Events{"1"});
}

// ── request_stream, request_sse_stream ──
TEST(RequestStream, PassesOnTheBytes) {
    const std::string text(1'000'000, 'x');
    Server server(reply("HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n" + text));
    std::string received;
    int calls = 0;
    const auto append = [&](std::string_view bytes) {
        received += bytes;
        ++calls;
        return true;
    };
    const auto response = nhttp::request_stream("GET", server.url, "", append, {.max_size = 10});
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->header("content-length"), "1000000");
    EXPECT_EQ(response->body, "");
    EXPECT_TRUE(received == text);
    EXPECT_GT(calls, 1);
}

TEST(RequestStream, CallbackStopsTheTransfer) {
    Server server([](Connection& c) {
        c.read_request();
        c.send("HTTP/1.1 200 OK\r\n\r\nabc");
        EXPECT_TRUE(c.wait_for_close());
    });
    const auto response = nhttp::request_stream("GET", server.url, "", [](std::string_view) { return false; });
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->status, 200);
}

TEST(RequestStream, OnlyPassesOnASuccess) {
    int count = 0;
    Server server([&](Connection& c) {
        c.read_request();
        if (++count == 1) c.send("HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 5\r\n\r\nmoved");
        else c.send("HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\nnone");
    });
    Events pieces;
    const auto response = nhttp::request_stream("GET", server.url, "", append_to(pieces), {.max_redirects = 1});
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(response->status, 404);
    EXPECT_EQ(response->body, "none");
    EXPECT_EQ(pieces, Events{});
}

TEST(RequestSseStream, WorksWithGet) {
    std::string request;
    Server server([&](Connection& c) {
        request = c.read_request();
        c.send(sse_head + "data: 1\n\ndata: 2\n\n");
    });
    Events events;
    const auto response = nhttp::request_sse_stream("GET", server.url, "", append_to(events));
    server.join();
    ASSERT_TRUE(response) << response.error().message;
    EXPECT_EQ(events, (Events{"1", "2"}));
    EXPECT_TRUE(request.starts_with("GET /v1 ")) << request;
    EXPECT_TRUE(request.contains("\r\nAccept: text/event-stream\r\n")) << request;
}

// ── Client ──
const std::string ok = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";

TEST(Client, ReusesTheConnection) {
    std::vector<std::string> requests;
    int connections = 0;
    Server server([&](Connection& c) {
        ++connections;
        for (std::string request; !(request = c.read_request()).empty();) {
            requests.push_back(request);
            c.send(ok);
        }
    });
    {
        nhttp::Client client;
        EXPECT_EQ(
            client.post_json(server.url, "{}", {.headers = {{"X-Key", "k"}}}).value_or(nhttp::HttpResponse{}).body,
            "ok");
        EXPECT_EQ(client.get(server.url).value_or(nhttp::HttpResponse{}).body, "ok");
        EXPECT_EQ(client.request("HEAD", server.url).value_or(nhttp::HttpResponse{}).body, "");
    }
    server.join();
    EXPECT_EQ(connections, 1);
    ASSERT_EQ(requests.size(), 3);
    // Nothing of the first request is left in the second one
    EXPECT_TRUE(requests[1].starts_with("GET ")) << requests[1];
    EXPECT_TRUE(requests[1].ends_with("\r\n\r\n")) << requests[1];
    EXPECT_FALSE(requests[1].contains("X-Key")) << requests[1];
    EXPECT_FALSE(requests[1].contains("Content-")) << requests[1];
}

TEST(Client, ConnectsAgainWhenTheServerHasClosed) {
    int connections = 0;
    Server server([&](Connection& c) {
        ++connections;
        c.read_request();
        c.send(ok);
    });
    nhttp::Client client;
    for (int i = 0; i < 3; ++i) {
        const auto response = client.post_json(server.url, "{}");
        ASSERT_TRUE(response) << response.error().message;
        EXPECT_EQ(response->body, "ok");
    }
    server.join();
    EXPECT_EQ(connections, 3);
}

TEST(Client, WorksAfterFailuresAndStops) {
    int connections = 0;
    Server server([&](Connection& c) {
        c.read_request();
        if (++connections == 1) {
            c.send(sse_head + "data: 1\n\n");
            c.wait_for_close();
        } else {
            c.send(ok);
        }
    });
    nhttp::Client client;
    EXPECT_FALSE(client.get("file:///"));
    EXPECT_TRUE(client.post_sse_stream(server.url, "{}", [](const nhttp::Event&) { return false; }));
    std::stop_source source;
    source.request_stop();
    EXPECT_FALSE(client.get("http://127.0.0.1:1/", {.stop = source.get_token()}));
    EXPECT_EQ(client.get(server.url).value_or(nhttp::HttpResponse{}).body, "ok");
}

TEST(Client, IsNotAvailableInsideItsOwnCallbackOrAfterAMove) {
    Server server(reply("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"));
    nhttp::Client client;
    std::string error;
    const auto response = client.request_stream("GET", server.url, "", [&](std::string_view) {
        error = client.get(server.url).error_or(nhttp::Error{}).message;
        return true;
    });
    EXPECT_TRUE(response);
    EXPECT_EQ(error, "client is in use, was moved from or could not be initialized");

    nhttp::Client moved = std::move(client);
    EXPECT_FALSE(client.get(server.url));
    EXPECT_TRUE(moved.get(server.url));
    client = std::move(moved);
    EXPECT_TRUE(client.get(server.url));
}

// ── Event format ──
Events parse(std::string_view text, std::size_t chunk_size) {
    Events events;
    nhttp::detail::SseParser parser(append_to(events));
    for (std::size_t i = 0; i < text.size(); i += chunk_size) parser.feed(text.substr(i, chunk_size));
    return events;
}

TEST(SseFormat, SameResultForAnyChunkSize) {
    const std::string text =
        ": comment\n\n"
        "event: delta\nid: 7\nretry: 10\ndata: one\n\n"
        "data:no space\n\n"
        "data:  two spaces\n\n"
        "data: first\ndata: second\ndata\n\n"
        "data: crlf\r\n\r\n"
        "data: cr\r\r"
        "data:\n\n"
        "database: x\n\n"
        "\n\n"
        "data: €\n\n"
        "data: incomplete\n";
    const Events expected = {"one", "no space", " two spaces", "first\nsecond\n", "crlf", "cr", "", "€"};
    for (std::size_t size = 1; size <= text.size(); ++size) EXPECT_EQ(parse(text, size), expected) << size;
}

TEST(SseFormat, NamesAndIds) {
    std::vector<nhttp::Event> events;
    nhttp::detail::SseParser parser([&](const nhttp::Event& event) {
        events.push_back(event);
        return true;
    });
    parser.feed(
        "data: a\n\n"
        "event: delta\nid: 1\ndata: b\n\n"
        "data: c\n\n"               // the name is gone, the id stays
        "event: lost\nid: 2\n\n"    // no event without data, but the id counts
        "event\nid:3\ndata: d\n\n"  // an empty name is the default one
        "id\ndata: e\n\n");
    const std::vector<std::array<std::string, 3>> expected = {
        {"message", "", "a"}, {"delta", "1", "b"}, {"message", "1", "c"}, {"message", "3", "d"}, {"message", "", "e"}};
    ASSERT_EQ(events.size(), expected.size());
    for (std::size_t i = 0; i < events.size(); ++i)
        EXPECT_EQ((std::array{events[i].name, events[i].id, events[i].data}), expected[i]) << i;
}

}  // namespace

int main(int argc, char** argv) {
    setenv("no_proxy", "127.0.0.1", 1);  // the tests only talk to the local server
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
