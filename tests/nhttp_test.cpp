// Tests for nhttp.hpp, using GoogleTest. See "Build and test" in the README.
#include "nhttp.hpp"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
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
        const std::string name = "Content-Length: ";
        const std::size_t length = std::stoul(request.substr(request.find(name) + name.size()));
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

// Accepts one connection on a free local port and passes it to the handler, on another thread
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
            const int client = accept(fd_, nullptr, nullptr);
            if (client < 0) return;
            Connection connection(client);
            handler(connection);
        });
    }
    ~Server() { join(); }
    void join() {
        if (!thread_.joinable()) return;
        shutdown(fd_, SHUT_RDWR);  // wakes accept() if nothing connected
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
nhttp::OnData append_to(Events& events) {
    return [&events](std::string_view data) {
        events.emplace_back(data);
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
    ASSERT_TRUE(response) << response.error();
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
        ASSERT_TRUE(response) << response.error();
        EXPECT_TRUE(request.substr(request.find("\r\n\r\n") + 4) == body);
        EXPECT_FALSE(request.contains("100-continue"));
    }
}

TEST(PostJson, HttpErrorIsAResponse) {
    Server server(reply("HTTP/1.1 429 Too Many Requests\r\nContent-Length: 4\r\n\r\nslow"));
    const auto response = nhttp::post_json(server.url, "{}");
    ASSERT_TRUE(response) << response.error();
    EXPECT_EQ(response->status, 429);
    EXPECT_EQ(response->body, "slow");
}

TEST(PostJson, DoesNotFollowRedirects) {
    Server server(reply("HTTP/1.1 307 Moved\r\nLocation: http://127.0.0.1:1/\r\nContent-Length: 0\r\n\r\n"));
    const auto response = nhttp::post_json(server.url, "{}");
    ASSERT_TRUE(response) << response.error();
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
    EXPECT_FALSE(refused.error().empty());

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
        EXPECT_EQ(response.error(), "header contains a line break or a null character");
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
    EXPECT_EQ(response.error(), "stopped");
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
    const auto response = nhttp::post_sse_stream(server.url, "{}", [&](std::string_view data) {
        events.emplace_back(data);
        ++received;
        return true;
    });
    server.join();
    ASSERT_TRUE(response) << response.error();
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "");
    EXPECT_EQ(events, (Events{R"({"a":1})", "[DONE]"}));
    EXPECT_TRUE(request.contains("\r\nAccept: text/event-stream\r\n")) << request;
}

TEST(PostSseStream, CallbackStopsTheTransfer) {
    Server server([](Connection& c) {
        c.read_request();
        c.send(sse_head + "data: 1\n\ndata: 2\n\ndata: 3\n\n");
        EXPECT_TRUE(c.wait_for_close());  // the server would keep the stream open
    });
    Events events;
    const auto start = Clock::now();
    const auto response = nhttp::post_sse_stream(server.url, "{}", [&](std::string_view data) {
        events.emplace_back(data);
        return data != "2";
    });
    ASSERT_TRUE(response) << response.error();
    EXPECT_EQ(response->status, 200);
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
                                                 [&](std::string_view) {
                                                     source.request_stop();
                                                     return true;
                                                 },
                                                 {.stop = source.get_token()});
    ASSERT_FALSE(response);
    EXPECT_EQ(response.error(), "stopped");
    EXPECT_LT(Clock::now() - start, 3s);
}

TEST(PostSseStream, OtherResponsesGoToTheBody) {
    for (const std::string head : {"401 Unauthorized\r\nContent-Type: text/event-stream",
                                   "200 OK\r\nContent-Type: application/json", "200 OK"}) {
        Server server(reply("HTTP/1.1 " + head + "\r\n\r\ndata: x\n\n"));
        Events events;
        const auto response = nhttp::post_sse_stream(server.url, "{}", append_to(events));
        ASSERT_TRUE(response) << response.error();
        EXPECT_EQ(response->body, "data: x\n\n") << head;
        EXPECT_EQ(events, Events{}) << head;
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

}  // namespace

int main(int argc, char** argv) {
    setenv("no_proxy", "127.0.0.1", 1);  // the tests only talk to the local server
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
