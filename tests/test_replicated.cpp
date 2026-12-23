// Replicated coordinators: state in a Kestrel event log, failover between coordinators,
// fencing of a deposed coordinator, standbys serving reads, rebuilding state from the log.

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <thread>

#include "gavel/event_log.h"
#include "gavel/http.h"
#include "gavel/json.h"
#include "gavel/remote_worker.h"
#include "gavel/service.h"
#include "kestrel/broker.h"
#include "kestrel/net.h"
#include "test_framework.h"

using namespace gavel;

namespace {

const std::string kProblemsDir = std::string(GAVEL_SOURCE_DIR) + "/problems";

uint16_t freePort() {
    kestrel::Fd fd = kestrel::net::listenTcp("127.0.0.1", 0);
    return kestrel::net::localPort(fd.get());
}

bool eventually(const std::function<bool()>& pred, int timeoutMs = 15000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return pred();
}

// Three Kestrel brokers with automatic leader election.
struct KestrelCluster {
    std::vector<std::unique_ptr<TempDir>> dirs;
    std::vector<uint16_t> ports;
    std::vector<std::unique_ptr<kestrel::Broker>> brokers;
    KestrelCluster() {
        for (int i = 0; i < 3; ++i) {
            dirs.push_back(std::make_unique<TempDir>());
            ports.push_back(freePort());
        }
        for (size_t i = 0; i < 3; ++i) {
            kestrel::BrokerConfig cfg;
            cfg.host = "127.0.0.1";
            cfg.port = ports[i];
            cfg.dataDir = dirs[i]->path();
            cfg.brokerId = static_cast<uint32_t>(i + 1);
            cfg.minInsyncReplicas = 2;
            cfg.heartbeatMs = 50;
            cfg.electionTimeoutMs = 300;
            cfg.partition.replicaLagMs = 2000;
            for (size_t j = 0; j < 3; ++j)
                if (j != i) cfg.peers.push_back({static_cast<uint32_t>(j + 1), "127.0.0.1", ports[j]});
            brokers.push_back(std::make_unique<kestrel::Broker>(cfg));
            brokers.back()->start();
        }
    }
    ~KestrelCluster() {
        for (auto& b : brokers) b->stop();
    }
    std::vector<std::pair<std::string, uint16_t>> endpoints() const {
        std::vector<std::pair<std::string, uint16_t>> out;
        for (auto p : ports) out.emplace_back("127.0.0.1", p);
        return out;
    }
};

struct Coordinator {
    TempDir dir;
    uint16_t port;
    std::unique_ptr<JudgeService> service;
    std::unique_ptr<HttpServer> http;
    Coordinator(const KestrelCluster& k, const std::string& id, uint16_t p, const std::string& topic = "gavel-events")
        : port(p) {
        ServiceOptions o;
        o.workDir = dir.path() / "work";
        o.workers = 0;
        o.leaseMs = 1500;
        o.eventLog = std::make_shared<KestrelEventLog>(k.endpoints(), topic);
        o.coordinatorId = id;
        o.advertise = "127.0.0.1:" + std::to_string(p);
        o.heartbeatMs = 100;
        o.failoverMs = 800;
        service = std::make_unique<JudgeService>(ProblemSet::load(kProblemsDir), detectLanguages(), o);
        service->start();
        HttpServer::Options ho;
        ho.port = p;
        ho.threads = 16;
        http = std::make_unique<HttpServer>(ho, [this](const HttpRequest& r) { return service->handle(r); });
        http->start();
    }
    void kill() {
        http->stop();
        service->stop();
    }
    ~Coordinator() {
        if (http) http->stop();
        if (service) service->stop();
    }
};

std::unique_ptr<RemoteWorker> worker(const std::vector<std::pair<std::string, uint16_t>>& coords, const std::string& name,
                                     uid_t uid, const std::filesystem::path& dir) {
    RemoteWorkerOptions o;
    o.coordinators = coords;
    o.name = name;
    o.slots = 2;
    o.workDir = dir / name;
    o.firstSandboxUid = uid;
    o.pollWaitMs = 300;
    auto w = std::make_unique<RemoteWorker>(ProblemSet::load(kProblemsDir), detectLanguages(), o);
    w->start();
    return w;
}

const char* kAc = "a, b = map(int, input().split())\nprint(a + b)\n";
const char* kWa = "a, b = map(int, input().split())\nprint(a - b)\n";

}  // namespace

TEST(replicated_one_coordinator_leads_and_standby_mirrors_state) {
    KestrelCluster k;
    Coordinator a(k, "A", freePort()), b(k, "B", freePort());
    CHECK(eventually([&] { return a.service->isLeader() != b.service->isLeader(); }));
    Coordinator& leader = a.service->isLeader() ? a : b;
    Coordinator& standby = a.service->isLeader() ? b : a;
    // The standby refuses writes and points at the leader.
    auto [st, body] = httpCall("127.0.0.1", standby.port, "POST", "/api/submissions",
                               Json(Json::Object{{"problem", "a-plus-b"}, {"language", "python"}, {"source", kAc}}).dump());
    CHECK_EQ(st, 503);
    CHECK_EQ(Json::parse(body).getString("leader"), "127.0.0.1:" + std::to_string(leader.port));

    TempDir wd;
    auto w = worker({{"127.0.0.1", a.port}, {"127.0.0.1", b.port}}, "w1", 63000, wd.path());
    const uint64_t id = leader.service->submit("a-plus-b", "python", kAc);
    CHECK(eventually([&] { return standby.service->submissionJson(id).getString("status") == "done"; }));
    CHECK_EQ(standby.service->submissionJson(id).getString("verdict"), std::string("AC"));  // reads from the standby
}

TEST(replicated_coordinator_failover_loses_no_submission) {
    KestrelCluster k;
    Coordinator a(k, "A", freePort()), b(k, "B", freePort());
    CHECK(eventually([&] { return a.service->isLeader() || b.service->isLeader(); }));
    Coordinator* leader = a.service->isLeader() ? &a : &b;
    Coordinator* standby = leader == &a ? &b : &a;
    TempDir wd;
    auto w = worker({{"127.0.0.1", a.port}, {"127.0.0.1", b.port}}, "w1", 63000, wd.path());
    std::map<uint64_t, std::string> want;
    for (int i = 0; i < 16; ++i) want[leader->service->submit("a-plus-b", "python", i % 2 ? kWa : kAc)] = i % 2 ? "WA" : "AC";
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // some are being judged right now
    leader->kill();
    CHECK(eventually([&] { return standby->service->isLeader(); }));
    for (int i = 0; i < 4; ++i) want[standby->service->submit("a-plus-b", "python", kAc)] = "AC";
    for (const auto& [id, verdict] : want) {
        CHECK(eventually([&] { return standby->service->submissionJson(id).getString("status") == "done"; }, 60000));
        CHECK_EQ(standby->service->submissionJson(id).getString("verdict"), verdict);
    }
    CHECK_EQ(standby->service->statsJson().getInt("judged"), static_cast<int64_t>(want.size()));
}

TEST(replicated_deposed_coordinator_is_fenced) {
    KestrelCluster k;
    Coordinator a(k, "A", freePort()), b(k, "B", freePort());
    CHECK(eventually([&] { return a.service->isLeader() || b.service->isLeader(); }));
    Coordinator* old = a.service->isLeader() ? &a : &b;
    Coordinator* other = old == &a ? &b : &a;
    old->service->pauseForTest(true);  // frozen (GC pause, partition): stops reading and heartbeating
    CHECK(eventually([&] { return other->service->isLeader(); }));
    // The old leader still believes it leads until it notices; anything it writes is fenced.
    bool refused = false;
    try {
        old->service->submit("a-plus-b", "python", kAc);
    } catch (const NotLeaderError&) {
        refused = true;
    } catch (const std::overflow_error&) {
        refused = true;
    }
    old->service->pauseForTest(false);
    CHECK(refused);
    CHECK(eventually([&] { return !old->service->isLeader(); }));
    CHECK(other->service->statsJson().getInt("judged") == 0);
}

TEST(replicated_state_is_rebuilt_from_the_log) {
    KestrelCluster k;
    TempDir wd;
    uint64_t done = 0, pending = 0;
    {
        Coordinator a(k, "A", freePort());
        CHECK(eventually([&] { return a.service->isLeader(); }));
        auto w = worker({{"127.0.0.1", a.port}}, "w1", 63000, wd.path());
        done = a.service->submit("a-plus-b", "python", kAc);
        CHECK(eventually([&] { return a.service->submissionJson(done).getString("status") == "done"; }, 30000));
        w->stop();
        pending = a.service->submit("a-plus-b", "python", kWa);  // nobody judges it before the crash
    }
    Coordinator c(k, "C", freePort());  // a brand-new coordinator: everything comes from the log
    CHECK(eventually([&] { return c.service->isLeader(); }));
    CHECK_EQ(c.service->submissionJson(done).getString("verdict"), std::string("AC"));
    auto w = worker({{"127.0.0.1", c.port}}, "w2", 63100, wd.path());
    CHECK(eventually([&] { return c.service->submissionJson(pending).getString("status") == "done"; }, 30000));
    CHECK_EQ(c.service->submissionJson(pending).getString("verdict"), std::string("WA"));
}
