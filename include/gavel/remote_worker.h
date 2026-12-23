#pragma once
// A remote judging node: pulls jobs from a coordinator (JudgeService) over HTTP, judges them in
// local sandboxes and posts the results back. See service.h for the protocol.
//
//   * Each slot long-polls POST /api/workers/lease for one job at a time (pull = natural load
//     balancing: a busy node simply asks less often).
//   * A renewal thread extends the leases of running jobs every leaseMs / 3. If the coordinator
//     says a lease is lost, the result of that job will be rejected anyway.
//   * crash() simulates a node dying mid-job (tests and the failure benchmark): it stops
//     renewing and drops every result, so the coordinator must re-queue the jobs.

#include <atomic>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gavel/judge.h"
#include "gavel/problem.h"

namespace gavel {

struct RemoteWorkerOptions {
    std::string coordinatorHost = "127.0.0.1";
    uint16_t coordinatorPort = 8080;
    // Replicated coordinators: every coordinator's address. The worker talks to the leader and
    // switches (following the leader hint in a 503, or trying the next one) when it changes.
    std::vector<std::pair<std::string, uint16_t>> coordinators;
    std::string name = "worker";
    size_t slots = 2;
    std::filesystem::path workDir = "/tmp/gavel-node";
    uid_t firstSandboxUid = 61000;
    int64_t pollWaitMs = 2000;
};

class RemoteWorker {
public:
    RemoteWorker(ProblemSet problems, std::vector<Language> languages, RemoteWorkerOptions options);
    ~RemoteWorker();
    RemoteWorker(const RemoteWorker&) = delete;
    RemoteWorker& operator=(const RemoteWorker&) = delete;

    void start();
    void stop();   // graceful: finishes running jobs and reports them
    void crash();  // abrupt: stops renewing and discards results (simulated node failure)

    uint64_t judged() const { return judged_; }    // results accepted by the coordinator
    uint64_t rejected() const { return rejected_; }  // results refused as stale

private:
    void slotLoop(size_t slot);
    void renewLoop();
    // POST to the current leader coordinator, following leader changes. Throws if none answers.
    std::pair<int, std::string> callLeader(const std::string& path, const std::string& body, int timeoutMs);

    ProblemSet problems_;
    std::vector<Language> languages_;
    RemoteWorkerOptions opt_;
    std::atomic<bool> running_{false};
    std::atomic<bool> crashed_{false};
    std::atomic<uint64_t> judged_{0}, rejected_{0};
    std::atomic<int64_t> leaseMs_{10000};
    std::mutex mu_;
    std::map<int64_t, int64_t> active_;  // job id -> lease token
    std::vector<std::pair<std::string, uint16_t>> coords_;
    std::atomic<size_t> current_{0};
    std::vector<std::thread> threads_;
};

}  // namespace gavel
