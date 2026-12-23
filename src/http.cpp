#include "gavel/http.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <system_error>

namespace gavel {
namespace {

void setTimeouts(int fd, int ms) {
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

bool sendAll(int fd, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t w = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        sent += static_cast<size_t>(w);
    }
    return true;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

std::string renderResponse(const HttpResponse& r) {
    std::string out = "HTTP/1.1 " + std::to_string(r.status) + " " + httpReason(r.status) + "\r\n";
    out += "Content-Type: " + r.contentType + "\r\n";
    out += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    out += "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
    out += r.body;
    return out;
}

HttpResponse jsonError(int status, const std::string& msg) {
    return {status, "application/json", "{\"error\":\"" + msg + "\"}"};
}

// Parses "head" (request line + headers) into req. Returns an error status or 0.
int parseHead(const std::string& head, HttpRequest& req) {
    size_t lineEnd = head.find("\r\n");
    const std::string requestLine = head.substr(0, lineEnd);
    const size_t sp1 = requestLine.find(' ');
    const size_t sp2 = requestLine.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return 400;
    req.method = requestLine.substr(0, sp1);
    std::string target = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string version = requestLine.substr(sp2 + 1);
    if (version != "HTTP/1.1" && version != "HTTP/1.0") return 505;
    if (target.empty() || target[0] != '/') return 400;
    const size_t q = target.find('?');
    req.path = target.substr(0, q);
    if (q != std::string::npos) req.query = target.substr(q + 1);

    size_t pos = lineEnd + 2;
    while (pos < head.size()) {
        const size_t e = head.find("\r\n", pos);
        const std::string line = head.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = e == std::string::npos ? head.size() : e + 2;
        if (line.empty()) continue;
        const size_t colon = line.find(':');
        if (colon == std::string::npos) return 400;
        req.headers[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }
    return 0;
}

}  // namespace

const char* httpReason(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        default: return "Unknown";
    }
}

HttpServer::HttpServer(Options options, Handler handler) : opt_(std::move(options)), handler_(std::move(handler)) {}

HttpServer::~HttpServer() { stop(); }

void HttpServer::start() {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* res = nullptr;
    const std::string service = std::to_string(opt_.port);
    if (int rc = ::getaddrinfo(opt_.host.c_str(), service.c_str(), &hints, &res); rc != 0) {
        throw std::runtime_error(std::string("getaddrinfo: ") + gai_strerror(rc));
    }
    listenFd_ = ::socket(res->ai_family, res->ai_socktype | SOCK_CLOEXEC, res->ai_protocol);
    int one = 1;
    ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (listenFd_ < 0 || ::bind(listenFd_, res->ai_addr, res->ai_addrlen) < 0 || ::listen(listenFd_, 512) < 0) {
        const int err = errno;
        ::freeaddrinfo(res);
        if (listenFd_ >= 0) ::close(listenFd_);
        throw std::system_error(err, std::generic_category(), "listen on " + opt_.host + ":" + service);
    }
    ::freeaddrinfo(res);
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    ::getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);

    running_ = true;
    for (size_t i = 0; i < std::max<size_t>(1, opt_.threads); ++i) workers_.emplace_back([this] { workerLoop(); });
    acceptThread_ = std::thread([this] { acceptLoop(); });
}

void HttpServer::stop() {
    if (!running_.exchange(false)) return;
    ::shutdown(listenFd_, SHUT_RDWR);  // wakes accept()
    if (acceptThread_.joinable()) acceptThread_.join();
    ::close(listenFd_);
    cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
    workers_.clear();
    std::lock_guard lock(mu_);
    for (int fd : pending_) ::close(fd);
    pending_.clear();
}

void HttpServer::acceptLoop() {
    while (running_) {
        const int fd = ::accept4(listenFd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            if (!running_) break;
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EMFILE || errno == ENFILE) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            break;
        }
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setTimeouts(fd, opt_.ioTimeoutMs);
        std::unique_lock lock(mu_);
        if (pending_.size() >= opt_.maxPendingConnections) {
            lock.unlock();
            sendAll(fd, renderResponse(jsonError(503, "server busy")));
            ::close(fd);
            continue;
        }
        pending_.push_back(fd);
        lock.unlock();
        cv_.notify_one();
    }
}

void HttpServer::workerLoop() {
    while (true) {
        int fd;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this] { return !running_ || !pending_.empty(); });
            if (!running_) return;
            fd = pending_.front();
            pending_.pop_front();
        }
        serve(fd);
        ::close(fd);
    }
}

void HttpServer::serve(int fd) {
    std::string buf;
    size_t headEnd = std::string::npos;
    char chunk[8192];
    while ((headEnd = buf.find("\r\n\r\n")) == std::string::npos) {
        if (buf.size() > opt_.maxHeaderBytes) {
            sendAll(fd, renderResponse(jsonError(431, "headers too large")));
            return;
        }
        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) sendAll(fd, renderResponse(jsonError(408, "timeout")));
            return;
        }
        buf.append(chunk, static_cast<size_t>(n));
    }

    HttpRequest req;
    if (int err = parseHead(buf.substr(0, headEnd), req); err != 0) {
        sendAll(fd, renderResponse(jsonError(err, "malformed request")));
        return;
    }
    if (req.headers.count("transfer-encoding")) {
        sendAll(fd, renderResponse(jsonError(411, "chunked bodies are not supported; send Content-Length")));
        return;
    }
    size_t contentLength = 0;
    if (auto it = req.headers.find("content-length"); it != req.headers.end()) {
        const std::string& v = it->second;
        if (v.empty() || v.size() > 12 || !std::all_of(v.begin(), v.end(), ::isdigit)) {
            sendAll(fd, renderResponse(jsonError(400, "bad Content-Length")));
            return;
        }
        contentLength = std::stoull(v);
    }
    if (contentLength > opt_.maxBodyBytes) {
        sendAll(fd, renderResponse(jsonError(413, "body too large")));
        return;
    }
    req.body = buf.substr(headEnd + 4);
    while (req.body.size() < contentLength) {
        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n <= 0) return;
        req.body.append(chunk, static_cast<size_t>(n));
    }
    req.body.resize(contentLength);

    HttpResponse resp;
    try {
        resp = handler_(req);
    } catch (const std::exception& e) {
        resp = jsonError(500, "internal error");
    }
    sendAll(fd, renderResponse(resp));
}

std::pair<int, std::string> httpCall(const std::string& host, uint16_t port, const std::string& method,
                                     const std::string& path, const std::string& body, int timeoutMs) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (int rc = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res); rc != 0) {
        throw std::runtime_error(std::string("getaddrinfo: ") + gai_strerror(rc));
    }
    const int fd = ::socket(res->ai_family, res->ai_socktype | SOCK_CLOEXEC, res->ai_protocol);
    setTimeouts(fd, timeoutMs);
    const int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    ::freeaddrinfo(res);
    if (rc < 0) {
        const int err = errno;
        ::close(fd);
        throw std::system_error(err, std::generic_category(), "connect");
    }
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n";
    if (!body.empty() || method == "POST") {
        req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n" + body;
    if (!sendAll(fd, req)) {
        ::close(fd);
        throw std::runtime_error("send failed");
    }
    std::string resp;
    char chunk[8192];
    ssize_t n;
    while ((n = ::recv(fd, chunk, sizeof(chunk), 0)) > 0) resp.append(chunk, static_cast<size_t>(n));
    ::close(fd);
    const size_t headEnd = resp.find("\r\n\r\n");
    if (resp.rfind("HTTP/1.", 0) != 0 || headEnd == std::string::npos) throw std::runtime_error("bad HTTP response");
    const int status = std::stoi(resp.substr(9, 3));
    return {status, resp.substr(headEnd + 4)};
}

}  // namespace gavel
