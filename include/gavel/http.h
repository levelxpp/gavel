#pragma once
// Minimal HTTP/1.1 server and client (one request per connection, Content-Length bodies).
// Enough for a JSON API; it deliberately rejects anything it does not understand.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gavel {

struct HttpRequest {
    std::string method;
    std::string path;   // without the query string
    std::string query;  // after '?', undecoded
    std::map<std::string, std::string> headers;  // lower-case names
    std::string body;
};

struct HttpResponse {
    int status = 200;
    std::string contentType = "application/json";
    std::string body;
};

class HttpServer {
public:
    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    struct Options {
        std::string host = "127.0.0.1";
        uint16_t port = 8080;  // 0 = any free port
        size_t threads = 8;
        size_t maxPendingConnections = 1024;
        size_t maxHeaderBytes = 16 * 1024;
        size_t maxBodyBytes = 256 * 1024;
        int ioTimeoutMs = 5000;
    };

    HttpServer(Options options, Handler handler);
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void start();
    void stop();
    uint16_t port() const { return port_; }

private:
    void acceptLoop();
    void workerLoop();
    void serve(int fd);

    Options opt_;
    Handler handler_;
    int listenFd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> running_{false};
    std::thread acceptThread_;
    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<int> pending_;
};

// Blocking client: returns {status, body}. Throws std::runtime_error on network errors.
std::pair<int, std::string> httpCall(const std::string& host, uint16_t port, const std::string& method,
                                     const std::string& path, const std::string& body = "", int timeoutMs = 10000);

const char* httpReason(int status);

}  // namespace gavel
