#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "kvstore/http_server.h"
#include "test_util.h"

namespace {

using kvstore::HttpRequest;
using kvstore::HttpResponse;
using kvstore::HttpServer;

class Client {
public:
    explicit Client(uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        KV_EXPECT(::connect(fd_, reinterpret_cast<sockaddr*>(&address),
                            sizeof(address)) == 0);
        const timeval timeout{5, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    }

    ~Client() { ::close(fd_); }

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void Send(std::string_view text) {
        KV_EXPECT(::send(fd_, text.data(), text.size(), 0) ==
                  static_cast<ssize_t>(text.size()));
    }

    // Reads one response: headers, then the body length they announce.
    std::string Receive() const {
        std::string response;
        char chunk[4096];
        size_t body_start = std::string::npos;
        size_t body_length = 0;
        while (true) {
            if (body_start != std::string::npos &&
                response.size() >= body_start + body_length) {
                break;
            }
            const ssize_t got = ::recv(fd_, chunk, sizeof(chunk), 0);
            if (got <= 0) {
                break;
            }
            response.append(chunk, static_cast<size_t>(got));
            if (body_start == std::string::npos) {
                body_start = response.find("\r\n\r\n");
                if (body_start != std::string::npos) {
                    body_start += 4;
                    const size_t length = response.find("Content-Length:");
                    KV_EXPECT(length != std::string::npos);
                    if (length == std::string::npos) {
                        break;
                    }
                    body_length = std::strtoul(response.c_str() + length + 15,
                                               nullptr, 10);
                }
            }
        }
        return response;
    }

    // True when the server has closed its end.
    bool Closed() const {
        char byte = 0;
        return ::recv(fd_, &byte, 1, 0) == 0;
    }

private:
    mutable int fd_ = -1;  // recv() on it does not change the connection
};

std::string GetRequest(std::string_view target) {
    return "GET " + std::string(target) + " HTTP/1.1\r\nHost: t\r\n\r\n";
}

bool Contains(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

struct Fixture {
    std::atomic<int> requests{0};
    std::string token_header;
    std::unique_ptr<HttpServer> server;
    uint16_t port = 0;

    Fixture() {
        server = std::make_unique<HttpServer>(
            [this](const HttpRequest& request) { return Handle(request); }, 2);
        KV_EXPECT(server->Start(0));
        port = server->port();
        KV_EXPECT(port != 0);
    }

    HttpResponse Handle(const HttpRequest& request) {
        ++requests;
        if (request.method == "GET" && request.path == "/hello") {
            token_header = request.Header("X-Token");
            return HttpResponse::Text("hi " + request.Query("name"));
        }
        if (request.method == "POST" && request.path == "/echo") {
            HttpResponse response = HttpResponse::OctetStream(request.body);
            response.status = 201;
            return response;
        }
        return HttpResponse::Error(404, "not found");
    }
};

KVTEST(HttpServerServesGetWithQuery) {
    Fixture fixture;
    Client client(fixture.port);
    client.Send(
        "GET /hello?name=ada%20l HTTP/1.1\r\nHost: t\r\n"
        "X-Token: abc\r\n\r\n");
    const std::string response = client.Receive();
    KV_EXPECT(Contains(response, "HTTP/1.1 200 OK\r\n"));
    KV_EXPECT(
        Contains(response, "Content-Type: text/plain; charset=utf-8\r\n"));
    KV_EXPECT(Contains(response, "Connection: keep-alive\r\n"));
    KV_EXPECT(Contains(response, "\r\n\r\nhi ada l"));
    KV_EXPECT_EQ(fixture.token_header, std::string("abc"));
}

KVTEST(HttpServerReturnsTheBodyOfAPost) {
    Fixture fixture;
    const std::string body = std::string(70000, 'x');
    Client client(fixture.port);
    client.Send(
        "POST /echo HTTP/1.1\r\nHost: t\r\nContent-Type: "
        "application/octet-stream\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body);
    const std::string response = client.Receive();
    KV_EXPECT(Contains(response, "HTTP/1.1 201 Created\r\n"));
    KV_EXPECT(Contains(response, "Content-Type: application/octet-stream\r\n"));
    KV_EXPECT(response.size() >= body.size());
    KV_EXPECT(response.compare(response.size() - body.size(), body.size(),
                               body) == 0);
    KV_EXPECT_EQ(fixture.requests.load(), 1);
}

KVTEST(HttpServerKeepsAConnectionAliveForTheNextRequest) {
    Fixture fixture;
    Client client(fixture.port);
    client.Send(GetRequest("/hello?name=one"));
    KV_EXPECT(Contains(client.Receive(), "hi one"));
    client.Send(GetRequest("/hello?name=two"));
    KV_EXPECT(Contains(client.Receive(), "hi two"));
    KV_EXPECT_EQ(fixture.requests.load(), 2);
}

KVTEST(HttpServerClosesWhenAskedTo) {
    Fixture fixture;
    Client client(fixture.port);
    client.Send(
        "GET /hello?name=bye HTTP/1.1\r\nHost: t\r\n"
        "Connection: close\r\n\r\n");
    KV_EXPECT(Contains(client.Receive(), "Connection: close\r\n"));
    KV_EXPECT(client.Closed());
}

KVTEST(HttpServerRejectsUnknownPaths) {
    Fixture fixture;
    Client client(fixture.port);
    client.Send(GetRequest("/nowhere"));
    const std::string response = client.Receive();
    KV_EXPECT(Contains(response, "HTTP/1.1 404 Not Found\r\n"));
    KV_EXPECT(Contains(response, "{\"error\":\"not found\"}"));
}

KVTEST(HttpServerDecodesThePath) {
    std::mutex seen_mutex;
    std::string seen_path;
    HttpServer server(
        [&](const HttpRequest& request) {
            std::lock_guard<std::mutex> lock(seen_mutex);
            seen_path = request.path;
            return HttpResponse::Text("ok");
        },
        1);
    KV_EXPECT(server.Start(0));
    Client client(server.port());
    client.Send(GetRequest("/keys/a%20b/c"));
    KV_EXPECT(Contains(client.Receive(), "HTTP/1.1 200 OK\r\n"));
    KV_EXPECT_EQ(seen_path, std::string("/keys/a b/c"));
    server.Stop();
}

KVTEST(HttpServerAnswersABadRequestLine) {
    Fixture fixture;
    Client client(fixture.port);
    client.Send("GARBAGE\r\n\r\n");
    KV_EXPECT(Contains(client.Receive(), "HTTP/1.1 400 Bad Request\r\n"));
}

}  // namespace
