#include "kvstore/http_server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>

#include "kvstore/json.h"

namespace kvstore {

namespace {

constexpr size_t kMaxHeaderBytes = 32 * 1024;
constexpr size_t kMaxBodyBytes = 64ULL * 1024 * 1024;
// An idle keep-alive connection is closed after this long.
constexpr int kIdleTimeoutSeconds = 5;

std::string ToLower(std::string_view text) {
    std::string lowered(text);
    std::transform(
        lowered.begin(), lowered.end(), lowered.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lowered;
}

std::string_view Trim(std::string_view text) {
    while (!text.empty() &&
           std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() &&
           std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

bool ParseHeaders(std::string_view head, HttpRequest& request) {
    size_t line_start = 0;
    bool first = true;
    while (line_start < head.size()) {
        const size_t line_end = head.find("\r\n", line_start);
        const std::string_view line =
            head.substr(line_start, line_end == std::string_view::npos
                                        ? std::string_view::npos
                                        : line_end - line_start);
        line_start =
            line_end == std::string_view::npos ? head.size() : line_end + 2;
        if (first) {
            first = false;
            const size_t method_end = line.find(' ');
            const size_t target_end = line.rfind(' ');
            if (method_end == std::string_view::npos ||
                target_end == std::string_view::npos ||
                target_end <= method_end + 1) {
                return false;
            }
            request.method = std::string(line.substr(0, method_end));
            request.version = std::string(line.substr(target_end + 1));
            const std::string_view target =
                line.substr(method_end + 1, target_end - method_end - 1);
            const size_t query_start = target.find('?');
            const std::string_view path = target.substr(0, query_start);
            request.path = UrlDecode(path);
            if (query_start != std::string_view::npos) {
                std::string_view query = target.substr(query_start + 1);
                while (!query.empty()) {
                    const size_t ampersand = query.find('&');
                    const std::string_view pair =
                        query.substr(0, ampersand == std::string_view::npos
                                            ? std::string_view::npos
                                            : ampersand);
                    query = ampersand == std::string_view::npos
                                ? std::string_view{}
                                : query.substr(ampersand + 1);
                    const size_t equals = pair.find('=');
                    const std::string name = UrlDecode(pair.substr(
                        0, equals == std::string_view::npos ? pair.size()
                                                            : equals));
                    const std::string value =
                        equals == std::string_view::npos
                            ? std::string()
                            : UrlDecode(pair.substr(equals + 1));
                    request.query[name] = value;
                }
            }
            continue;
        }
        if (line.empty()) {
            return true;
        }
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            continue;
        }
        request.headers[ToLower(line.substr(0, colon))] =
            std::string(Trim(line.substr(colon + 1)));
    }
    return true;
}

std::string StatusLine(int status, const char* message) {
    return "HTTP/1.1 " + std::to_string(status) + " " + message + "\r\n";
}

bool SendAll(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t sent = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        data.remove_prefix(static_cast<size_t>(sent));
    }
    return true;
}

bool SendResponse(int fd, const HttpResponse& response, bool keep_alive) {
    std::string head = StatusLine(response.status, response.StatusMessage());
    head += "Content-Type: " + response.content_type + "\r\n";
    head += "Content-Length: " + std::to_string(response.body.size()) + "\r\n";
    head += "Connection: ";
    head += keep_alive ? "keep-alive" : "close";
    head += "\r\nCache-Control: no-store\r\n\r\n";
    if (!SendAll(fd, head)) {
        return false;
    }
    return SendAll(fd, response.body);
}

}  // namespace

std::string UrlDecode(std::string_view text) {
    std::string decoded;
    decoded.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '+') {
            decoded.push_back(' ');
            continue;
        }
        if (c == '%' && i + 2 < text.size() &&
            std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
            const int high =
                std::isdigit(static_cast<unsigned char>(text[i + 1]))
                    ? text[i + 1] - '0'
                    : (std::tolower(text[i + 1]) - 'a' + 10);
            const int low =
                std::isdigit(static_cast<unsigned char>(text[i + 2]))
                    ? text[i + 2] - '0'
                    : (std::tolower(text[i + 2]) - 'a' + 10);
            decoded.push_back(static_cast<char>((high << 4) | low));
            i += 2;
            continue;
        }
        decoded.push_back(c);
    }
    return decoded;
}

std::string HttpRequest::Header(std::string_view name) const {
    const auto it = headers.find(ToLower(name));
    return it == headers.end() ? std::string() : it->second;
}

std::string HttpRequest::Query(std::string_view name) const {
    const auto it = query.find(std::string(name));
    return it == query.end() ? std::string() : it->second;
}

HttpResponse HttpResponse::Text(std::string body, int status) {
    HttpResponse response;
    response.status = status;
    response.body = std::move(body);
    return response;
}

HttpResponse HttpResponse::Json(std::string body, int status) {
    HttpResponse response;
    response.status = status;
    response.content_type = "application/json";
    response.body = std::move(body);
    return response;
}

HttpResponse HttpResponse::Html(std::string body) {
    HttpResponse response;
    response.content_type = "text/html; charset=utf-8";
    response.body = std::move(body);
    return response;
}

HttpResponse HttpResponse::OctetStream(std::string body) {
    HttpResponse response;
    response.content_type = "application/octet-stream";
    response.body = std::move(body);
    return response;
}

HttpResponse HttpResponse::Error(int status, const std::string& message) {
    HttpResponse response;
    response.status = status;
    response.content_type = "application/json";
    response.body = "{\"error\":";
    AppendJsonString(response.body, message);
    response.body.push_back('}');
    return response;
}

const char* HttpResponse::StatusMessage() const {
    switch (status) {
        case 200:
            return "OK";
        case 201:
            return "Created";
        case 204:
            return "No Content";
        case 400:
            return "Bad Request";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 409:
            return "Conflict";
        case 413:
            return "Payload Too Large";
        case 500:
            return "Internal Server Error";
        case 501:
            return "Not Implemented";
        case 503:
            return "Service Unavailable";
        default:
            return "Unknown";
    }
}

HttpServer::HttpServer(HttpHandler handler, size_t worker_threads)
    : handler_(std::move(handler)), workers_(worker_threads) {}

HttpServer::~HttpServer() {
    Stop();
}

Expected<void, std::string> HttpServer::Start(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return Unexpected(std::string("socket: ") + std::strerror(errno));
    }
    const int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) <
        0) {
        const std::string error = std::strerror(errno);
        ::close(fd);
        return Unexpected("bind to port " + std::to_string(port) + ": " +
                          error);
    }
    if (::listen(fd, 128) < 0) {
        const std::string error = std::strerror(errno);
        ::close(fd);
        return Unexpected("listen: " + error);
    }
    socklen_t length = sizeof(address);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length);
    port_.store(ntohs(address.sin_port));
    listen_fd_.store(fd);
    stopping_.store(false);
    accept_thread_ = std::thread([this] { AcceptLoop(); });
    return {};
}

void HttpServer::Stop() {
    const int fd = listen_fd_.exchange(-1);
    stopping_.store(true);
    if (fd >= 0) {
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    // Unblock workers waiting on idle keep-alive connections.
    std::lock_guard<std::mutex> lock(connections_mutex_);
    for (int connection : connections_) {
        ::shutdown(connection, SHUT_RDWR);
    }
}

void HttpServer::AcceptLoop() {
    while (!stopping_.load()) {
        const int connection = ::accept(listen_fd_.load(), nullptr, nullptr);
        if (connection < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        const int no_delay = 1;
        ::setsockopt(connection, IPPROTO_TCP, TCP_NODELAY, &no_delay,
                     sizeof(no_delay));
        {
            std::lock_guard<std::mutex> lock(connections_mutex_);
            connections_.insert(connection);
        }
        workers_.Submit([this, connection] { ServeConnection(connection); });
    }
}

void HttpServer::ServeConnection(int fd) {
    const timeval timeout{kIdleTimeoutSeconds, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    std::string buffer;
    bool keep_alive = true;
    while (keep_alive && !stopping_.load()) {
        size_t header_end = buffer.find("\r\n\r\n");
        while (header_end == std::string::npos) {
            if (buffer.size() > kMaxHeaderBytes) {
                SendResponse(fd, HttpResponse::Error(413, "headers too large"),
                             false);
                keep_alive = false;
                break;
            }
            char chunk[8192];
            const ssize_t received = ::recv(fd, chunk, sizeof(chunk), 0);
            if (received <= 0) {
                keep_alive = false;
                break;
            }
            buffer.append(chunk, static_cast<size_t>(received));
            header_end = buffer.find("\r\n\r\n");
        }
        if (!keep_alive) {
            break;
        }

        HttpRequest request;
        if (!ParseHeaders(std::string_view(buffer).substr(0, header_end),
                          request)) {
            SendResponse(fd, HttpResponse::Error(400, "malformed request"),
                         false);
            break;
        }
        const size_t body_start = header_end + 4;
        size_t body_length = 0;
        const std::string length = request.Header("content-length");
        if (!length.empty()) {
            body_length =
                static_cast<size_t>(std::strtoull(length.c_str(), nullptr, 10));
        }
        if (body_length > kMaxBodyBytes) {
            SendResponse(fd, HttpResponse::Error(413, "body too large"), false);
            break;
        }
        while (buffer.size() < body_start + body_length) {
            char chunk[65536];
            const ssize_t received = ::recv(fd, chunk, sizeof(chunk), 0);
            if (received <= 0) {
                keep_alive = false;
                break;
            }
            buffer.append(chunk, static_cast<size_t>(received));
        }
        if (!keep_alive) {
            break;
        }
        request.body.assign(buffer, body_start, body_length);
        buffer.erase(0, body_start + body_length);

        const std::string connection = ToLower(request.Header("connection"));
        keep_alive = request.version == "HTTP/1.1" ? connection != "close"
                                                   : connection == "keep-alive";
        const HttpResponse response = handler_(request);
        if (!SendResponse(fd, response, keep_alive)) {
            break;
        }
    }
    {
        std::lock_guard<std::mutex> lock(connections_mutex_);
        connections_.erase(fd);
    }
    ::close(fd);
}

}  // namespace kvstore
