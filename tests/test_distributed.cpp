// Distributed judging: a coordinator with no local workers, remote worker nodes pulling jobs,
// lease expiry after a worker crash, and fencing of stale results.

#include <chrono>
#include <iostream>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <thread>

#include "gavel/http.h"
#include "gavel/json.h"
#include "gavel/remote_worker.h"
#include "gavel/service.h"
#include "test_framework.h"

using namespace gavel;

namespace {

std::string readFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

const std::string kProblems = std::string(GAVEL_SOURCE_DIR) + "/problems";
const std::string kExamples = std::string(GAVEL_SOURCE_DIR) + "/examples/";

struct Coordinator {
    TempDir dir;
    JudgeService service;
    HttpServer http;
    explicit Coordinator(int64_t leaseMs)
        : service(ProblemSet::load(kProblems), detectLanguages(),
                  [&] {
                      ServiceOptions o;
                      o.workDir = dir.path() / "work";
                      o.workers = 0;  // judge nothing locally
                      o.leaseMs = leaseMs;
                      return o;
                  }()),
          http([] {
                   HttpServer::Options o;
                   o.port = 0;
                   o.threads = 16;
                   return o;
               }(),
               [this](const HttpRequest& r) { return service.handle(r); }) {
        service.start();
        http.start();
    }
    ~Coordinator() {
        http.stop();
        service.stop();
    }
    std::pair<int, Json> post(const std::string& path, const Json& body) {
        auto [st, text] = httpCall("127.0.0.1", http.port(), "POST", path, body.dump());
        return {st, Json::parse(text)};
    }
    int64_t submit(const std::string& problem, const std::string& lang, const std::string& source) {
        auto [st, j] = post("/api/submissions", Json::Object{{"problem", problem}, {"language", lang}, {"source", source}});
        CHECK_EQ(st, 202);
        return j.getInt("id");
    }
    Json waitDone(int64_t id, int timeoutMs = 60000) {
        for (int waited = 0; waited < timeoutMs; waited += 50) {
            Json j = service.submissionJson(static_cast<uint64_t>(id));
            if (j.getString("status") == "done") return j;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        throw std::runtime_error("submission never finished");
    }
};

std::unique_ptr<RemoteWorker> node(Coordinator& c, const std::string& name, size_t slots, uid_t uidBase,
                                   const std::filesystem::path& dir) {
    RemoteWorkerOptions o;
    o.coordinatorPort = c.http.port();
    o.name = name;
    o.slots = slots;
    o.workDir = dir / name;
    o.firstSandboxUid = uidBase;
    o.pollWaitMs = 500;
    auto w = std::make_unique<RemoteWorker>(ProblemSet::load(kProblems), detectLanguages(), o);
    w->start();
    return w;
}

}  // namespace

TEST(distributed_remote_nodes_judge_every_submission) {
    Coordinator c(3000);
    auto a = node(c, "node-a", 2, 61000, c.dir.path());
    auto b = node(c, "node-b", 2, 62000, c.dir.path());
    const std::string ac = readFile(kExamples + "ab_ac.cpp"), wa = readFile(kExamples + "ab_wa.cpp"),
                      ce = readFile(kExamples + "ab_ce.cpp");
    std::vector<std::pair<int64_t, std::string>> subs;
    for (int i = 0; i < 4; ++i) {
        subs.emplace_back(c.submit("a-plus-b", "cpp", ac), "AC");
        subs.emplace_back(c.submit("a-plus-b", "cpp", wa), "WA");
        subs.emplace_back(c.submit("a-plus-b", "cpp", ce), "CE");
    }
    std::set<std::string> nodes;
    for (const auto& [id, want] : subs) {
        const Json j = c.waitDone(id);
        CHECK_EQ(j.getString("verdict"), want);
        nodes.insert(j.getString("judged_by"));
    }
    CHECK(nodes.count("node-a") + nodes.count("node-b") >= 1);
    CHECK_EQ(a->judged() + b->judged(), static_cast<uint64_t>(subs.size()));
    const Json st = c.service.statsJson();
    CHECK_EQ(st.getInt("remote_workers"), 2);
    CHECK_EQ(st.getInt("stale_results_rejected"), 0);
}

TEST(distributed_jobs_of_a_crashed_node_are_requeued) {
    Coordinator c(800);
    auto a = node(c, "node-a", 2, 61000, c.dir.path());
    const std::string slow = readFile(kExamples + "fib_naive.cpp");  // TLE: holds a slot ~1 s per test
    const std::string ac = readFile(kExamples + "ab_ac.cpp");
    std::vector<int64_t> ids;
    for (int i = 0; i < 3; ++i) ids.push_back(c.submit("fib-mod", "cpp", slow));
    for (int i = 0; i < 3; ++i) ids.push_back(c.submit("a-plus-b", "cpp", ac));
    // Let node A take jobs, then kill it mid-judging.
    for (int i = 0; i < 200 && c.service.statsJson().getInt("judging") == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(c.service.statsJson().getInt("judging") > 0);
    a->crash();
    auto b = node(c, "node-b", 2, 62000, c.dir.path());
    for (size_t i = 0; i < ids.size(); ++i) {
        const Json j = c.waitDone(ids[i]);
        CHECK_EQ(j.getString("verdict"), std::string(i < 3 ? "TLE" : "AC"));
        CHECK(j.getString("judged_by") != "coordinator");
    }
    const Json st = c.service.statsJson();
    CHECK(st.getInt("leases_expired") >= 1);
    CHECK_EQ(st.getInt("judged"), static_cast<int64_t>(ids.size()));  // each judged exactly once
}

TEST(distributed_stale_result_is_fenced) {
    Coordinator c(300);
    const int64_t id = c.submit("a-plus-b", "python", "print(1)\n");
    auto lease = [&](const std::string& worker) {
        auto [st, j] = c.post("/api/workers/lease", Json::Object{{"worker", worker}, {"max", 1}, {"wait_ms", 1000}});
        CHECK_EQ(st, 200);
        CHECK_EQ(j["jobs"].asArray().size(), static_cast<size_t>(1));
        return j["jobs"].asArray()[0].getInt("token");
    };
    auto result = [&](const std::string& worker, int64_t token, const std::string& verdict) {
        JudgeResult r;
        r.verdict = verdict == "AC" ? Verdict::Accepted : Verdict::WrongAnswer;
        return c.post("/api/workers/result",
                      Json::Object{{"worker", worker}, {"id", id}, {"token", token}, {"result", judgeResultToJson(r)}})
            .first;
    };
    const int64_t t1 = lease("zombie");
    std::this_thread::sleep_for(std::chrono::milliseconds(700));  // lease expires, job re-queued
    const int64_t t2 = lease("fresh");
    CHECK(t2 != t1);
    CHECK_EQ(result("zombie", t1, "AC"), 409);  // the zombie wakes up: rejected
    CHECK_EQ(result("fresh", t2, "WA"), 200);
    CHECK_EQ(result("fresh", t2, "AC"), 409);  // no second verdict
    const Json j = c.waitDone(id);
    CHECK_EQ(j.getString("verdict"), std::string("WA"));
    CHECK_EQ(j.getString("judged_by"), std::string("fresh"));
    CHECK_EQ(j.getInt("attempts"), 2);
}

TEST(distributed_gives_up_after_max_attempts) {
    Coordinator c(150);
    const int64_t id = c.submit("a-plus-b", "python", "print(1)\n");
    for (int i = 0; i < 3; ++i) {
        auto [st, j] = c.post("/api/workers/lease", Json::Object{{"worker", "flaky"}, {"wait_ms", 2000}});
        CHECK_EQ(j["jobs"].asArray().size(), static_cast<size_t>(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));  // never reports back
    }
    const Json j = c.waitDone(id, 3000);
    CHECK_EQ(j.getString("verdict"), std::string("IE"));
}

TEST(distributed_leases_only_problems_the_node_has) {
    Coordinator c(1000);
    c.submit("a-plus-b", "python", "print(1)\n");
    auto [st, j] = c.post("/api/workers/lease",
                          Json::Object{{"worker", "w"}, {"wait_ms", 200}, {"problems", Json::Array{"fib-mod"}}});
    CHECK_EQ(st, 200);
    CHECK(j["jobs"].asArray().empty());
    auto [st2, j2] = c.post("/api/workers/lease",
                            Json::Object{{"worker", "w"}, {"wait_ms", 200}, {"problems", Json::Array{"a-plus-b"}}});
    CHECK_EQ(j2["jobs"].asArray().size(), static_cast<size_t>(1));
}
