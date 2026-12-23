// Service + HTTP end-to-end tests: real server on a free port, real submissions.

#include <chrono>
#include <thread>

#include "gavel/http.h"
#include "gavel/json.h"
#include "gavel/service.h"
#include "test_framework.h"

using namespace gavel;

namespace {

struct Server {
    TempDir dir;
    JudgeService service;
    HttpServer http;
    Server(size_t workers, size_t maxQueue)
        : service(ProblemSet::load(std::string(GAVEL_SOURCE_DIR) + "/problems"), detectLanguages(),
                  [&] {
                      ServiceOptions o;
                      o.workDir = dir.path() / "work";
                      o.workers = workers;
                      o.maxQueue = maxQueue;
                      return o;
                  }()),
          http([] {
                   HttpServer::Options o;
                   o.port = 0;
                   o.threads = 8;
                   return o;
               }(),
               [this](const HttpRequest& r) { return service.handle(r); }) {
        service.start();
        http.start();
    }
    ~Server() {
        http.stop();
        service.stop();
    }
    std::pair<int, Json> call(const std::string& method, const std::string& path, const std::string& body = "") {
        auto [status, text] = httpCall("127.0.0.1", http.port(), method, path, body);
        return {status, Json::parse(text)};
    }
    Json waitDone(int64_t id) {
        for (int i = 0; i < 600; ++i) {
            auto [st, j] = call("GET", "/api/submissions/" + std::to_string(id));
            if (j.getString("status") == "done") return j;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        throw std::runtime_error("submission never finished");
    }
};

std::string submission(const std::string& problem, const std::string& lang, const std::string& source) {
    return Json(Json::Object{{"problem", problem}, {"language", lang}, {"source", source}}).dump();
}

const char* kAbPython = "a, b = map(int, input().split())\nprint(a + b)\n";

}  // namespace

TEST(server_metadata_endpoints) {
    Server s(1, 10);
    auto [st, health] = s.call("GET", "/api/health");
    CHECK_EQ(st, 200);
    CHECK(health["ok"].asBool());
    auto [st2, probs] = s.call("GET", "/api/problems");
    CHECK_EQ(st2, 200);
    CHECK(probs.asArray().size() >= 4);
    auto [st3, p] = s.call("GET", "/api/problems/a-plus-b");
    CHECK_EQ(st3, 200);
    CHECK(!p.getString("statement").empty());
    CHECK_EQ(s.call("GET", "/api/problems/nope").first, 404);
    CHECK_EQ(s.call("GET", "/api/languages").first, 200);
    CHECK_EQ(s.call("GET", "/nope").first, 404);
    auto [code, html] = httpCall("127.0.0.1", s.http.port(), "GET", "/");
    CHECK_EQ(code, 200);
    CHECK(contains(html, "<title>Gavel"));
}

TEST(server_judges_submissions_end_to_end) {
    Server s(2, 10);
    auto [st, sub] = s.call("POST", "/api/submissions", submission("a-plus-b", "python", kAbPython));
    CHECK_EQ(st, 202);
    const Json done = s.waitDone(sub.getInt("id"));
    CHECK_EQ(done.getString("verdict"), std::string("AC"));
    CHECK_EQ(done.getInt("tests_passed"), done.getInt("tests_total"));
    auto [st2, sub2] = s.call("POST", "/api/submissions", submission("a-plus-b", "python", "print(42)\n"));
    CHECK_EQ(s.waitDone(sub2.getInt("id")).getString("verdict"), std::string("WA"));
    const Json stats = s.call("GET", "/api/stats").second;
    CHECK_EQ(stats.getInt("judged"), 2);
    CHECK_EQ(stats["verdicts"].getInt("AC"), 1);
}

TEST(server_validates_input) {
    Server s(1, 10);
    CHECK_EQ(s.call("POST", "/api/submissions", "not json").first, 400);
    CHECK_EQ(s.call("POST", "/api/submissions", "{\"problem\": 1}").first, 400);
    CHECK_EQ(s.call("POST", "/api/submissions", submission("nope", "python", "x")).first, 400);
    CHECK_EQ(s.call("POST", "/api/submissions", submission("a-plus-b", "cobol", "x")).first, 400);
    CHECK_EQ(s.call("POST", "/api/submissions", submission("a-plus-b", "python", "")).first, 400);
    CHECK_EQ(s.call("POST", "/api/submissions", submission("a-plus-b", "python", std::string(70000, 'x'))).first, 400);
    CHECK_EQ(s.call("GET", "/api/submissions").first, 405);
    CHECK_EQ(s.call("GET", "/api/submissions/abc").first, 400);
    CHECK_EQ(s.call("GET", "/api/submissions/999999").first, 404);
}

TEST(server_rejects_oversized_and_malformed_http) {
    Server s(1, 10);
    auto [code, body] = httpCall("127.0.0.1", s.http.port(), "POST", "/api/submissions", std::string(300 * 1024, 'x'));
    CHECK_EQ(code, 413);
}

TEST(server_applies_backpressure_when_queue_is_full) {
    Server s(1, 2);
    // A slow submission occupies the only worker, then the queue fills up.
    const std::string slow = "import time\ntime.sleep(0.8)\na, b = map(int, input().split())\nprint(a + b)\n";
    int accepted = 0, rejected = 0;
    for (int i = 0; i < 6; ++i) {
        const int st = s.call("POST", "/api/submissions", submission("a-plus-b", "python", slow)).first;
        if (st == 202) ++accepted;
        else if (st == 503) ++rejected;
    }
    CHECK(rejected >= 1);
    CHECK(accepted >= 2);
}

TEST(server_handles_concurrent_clients) {
    Server s(2, 1000);
    std::vector<std::thread> clients;
    std::atomic<int> ac{0}, other{0};
    for (int c = 0; c < 6; ++c) {
        clients.emplace_back([&] {
            for (int i = 0; i < 3; ++i) {
                auto [st, sub] = s.call("POST", "/api/submissions", submission("a-plus-b", "python", kAbPython));
                if (st != 202) {
                    std::fprintf(stderr, "  submit -> %d %s\n", st, sub.dump().c_str());
                    ++other;
                    continue;
                }
                const Json done = s.waitDone(sub.getInt("id"));
                if (done.getString("verdict") == "AC") {
                    ++ac;
                } else {
                    std::fprintf(stderr, "  unexpected: %s\n", done.dump().c_str());
                    ++other;
                }
            }
        });
    }
    for (auto& t : clients) t.join();
    CHECK_EQ(ac.load(), 18);
    CHECK_EQ(other.load(), 0);
}
