#pragma once

// A small HTTP/1.1 server for the dashboard and the REST API: a accept
// thread and a worker pool, keep-alive, and a limit on header and body
// size. Requests are handed to one handler function; every request gets a
// response object back.

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>

#include "kvstore/expected.h"
#include "kvstore/thread_pool.h"

namespace kvstore {

struct HttpRequest {
    std::string method;
    std::string path;  // percent-decoded
    std::string version;
    std::map<std::string, std::string> headers;  // names in lower case
    std::map<std::string, std::string> query;    // percent-decoded
    std::string body;

    // The header's value, or empty.
    std::string Header(std::string_view name) const;
    // The query parameter's value, or empty.
    std::string Query(std::string_view name) const;
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "text/plain; charset=utf-8";
    std::string body;

    static HttpResponse Text(std::string body, int status = 200);
    static HttpResponse Json(std::string body, int status = 200);
    static HttpResponse Html(std::string body);
    static HttpResponse OctetStream(std::string body);
    static HttpResponse Error(int status, const std::string& message);

    const char* StatusMessage() const;
};

using HttpHandler = std::function<HttpResponse(const HttpRequest&)>;

class HttpServer {
public:
    explicit HttpServer(HttpHandler handler, size_t worker_threads = 8);
    ~HttpServer();

    // Binds to `port` on every interface; port 0 picks a free port, which
    // port() then reports.
    Expected<void, std::string> Start(uint16_t port);
    void Stop();

    uint16_t port() const { return port_.load(); }

private:
    void AcceptLoop();
    void ServeConnection(int fd);

    HttpHandler handler_;
    ThreadPool workers_;
    std::thread accept_thread_;
    std::atomic<int> listen_fd_{-1};
    std::atomic<uint16_t> port_{0};
    std::atomic<bool> stopping_{false};
    std::mutex connections_mutex_;
    std::set<int> connections_;
};

// Decodes %XX escapes and '+' as space.
std::string UrlDecode(std::string_view text);

}  // namespace kvstore
