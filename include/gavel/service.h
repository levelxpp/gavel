#pragma once
// The judging service: a bounded submission queue drained by a pool of workers, each with its
// own sandbox slot (scratch directory + dedicated uid), plus the JSON API on top of it.
//
//   POST /api/submissions        {"problem": "a-plus-b", "language": "cpp", "source": "..."}
//                                -> 202 {"id": 7, "status": "queued", "queue_position": 3}
//   GET  /api/submissions/{id}   -> status, verdict, time, memory and per-test results
//   GET  /api/problems[/{id}]    GET /api/languages    GET /api/stats    GET /api/health
//   GET  /                       small web page to try it out
//
// Distributed judging: remote worker nodes (gavel-worker, remote_worker.h) pull jobs over HTTP.
//   POST /api/workers/lease   {"worker": "w1", "max": 2, "wait_ms": 2000, "problems": [...]}
//                             -> {"jobs": [{"id", "token", "problem", "language", "source", "lease_ms"}]}
//   POST /api/workers/renew   {"worker": "w1", "jobs": [{"id", "token"}]} -> {"renewed": [...], "lost": [...]}
//   POST /api/workers/result  {"worker": "w1", "id", "token", "result": {...}} -> 200, or 409 if stale
// A lease expires unless renewed; the job then goes back to the front of the queue (at most
// maxAttempts times). Every lease has a fresh token (a fencing token): a result is accepted only
// with the job's current token, so a slow or partitioned worker can never record a second,
// different verdict. Exactly one verdict per submission, even when workers crash.
//
// Replicated coordinators (ServiceOptions::eventLog): every state change is first appended to a
// Kestrel-backed event log and applied only when read back, so the coordinator's state is a
// deterministic replay of the log, and any number of standby coordinators keep an identical copy
// (and serve reads). Leadership is decided by the log itself: a standby that sees no event from
// the leader for failoverMs appends a "claim" with a higher epoch; the first claim in log order
// wins. Events carry their author's epoch, and replay ignores events from anyone but the current
// leader (log-based fencing), so a deposed leader that keeps running cannot change any state:
// its submit() sees its own event fenced and answers 503 instead of a fake 202.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <stdexcept>
#include <thread>
#include <vector>

#include "gavel/http.h"
#include "gavel/json.h"
#include "gavel/judge.h"
#include "gavel/event_log.h"
#include "gavel/problem.h"

namespace gavel {

struct ServiceOptions {
    std::filesystem::path workDir = "/tmp/gavel-work";
    size_t workers = 2;
    size_t maxQueue = 1000;            // submissions waiting; more -> HTTP 503 (backpressure)
    size_t maxStoredResults = 10000;   // finished submissions kept in memory
    size_t maxSourceBytes = 64 * 1024;
    uid_t firstSandboxUid = 60000;     // worker i uses uid firstSandboxUid + i
    int64_t leaseMs = 10000;           // remote job lease; workers renew every leaseMs / 3
    int maxAttempts = 3;               // leases per submission before giving up (InternalError)

    // Replicated coordinators (optional)
    std::shared_ptr<EventLog> eventLog;
    std::string coordinatorId = "coordinator";
    std::string advertise;              // host:port of this coordinator, shown to clients as a leader hint
    int64_t heartbeatMs = 300;
    int64_t failoverMs = 1500;
};

// Thrown by submit() on a coordinator that is not (or no longer) the leader.
struct NotLeaderError : std::runtime_error {
    std::string leader;  // host:port hint, may be empty
    explicit NotLeaderError(std::string hint)
        : std::runtime_error("this coordinator is not the leader"), leader(std::move(hint)) {}
};

// JSON form of a judge result, used between workers and the coordinator.
Json judgeResultToJson(const JudgeResult& r);
JudgeResult judgeResultFromJson(const Json& j);  // throws std::invalid_argument on bad input

class JudgeService {
public:
    JudgeService(ProblemSet problems, std::vector<Language> languages, ServiceOptions options);
    ~JudgeService();
    JudgeService(const JudgeService&) = delete;
    JudgeService& operator=(const JudgeService&) = delete;

    void start();
    void stop();  // stops accepting work, finishes running submissions, joins workers

    HttpResponse handle(const HttpRequest& req);  // the HTTP API

    // Direct API (also used by the HTTP layer). submit() returns an id, or throws
    // std::invalid_argument (bad input) / std::overflow_error (queue full).
    uint64_t submit(const std::string& problemId, const std::string& language, const std::string& source);
    Json submissionJson(uint64_t id) const;  // null Json if unknown
    Json statsJson() const;
    bool isLeader() const { return leader_; }
    void pauseForTest(bool paused) { paused_ = paused; }  // simulates a frozen/partitioned coordinator

private:
    enum class State { Queued, Judging, Done };
    struct Submission {
        uint64_t id = 0;
        int attempts = 0;
        uint64_t leaseToken = 0;      // 0 = not leased to a remote worker
        std::string leaseWorker;
        std::chrono::steady_clock::time_point leaseExpiry;
        std::string judgedBy;         // "local-N" or remote worker name
        bool committing = false;      // replicated mode: verdict being appended to the log
        std::string problemId;
        std::string language;
        std::string source;
        State state = State::Queued;
        JudgeResult result;
        std::chrono::steady_clock::time_point created, started, finished;
    };

    void workerLoop(size_t slot);
    void reaperLoop();
    void finish(Submission& s, JudgeResult result, const std::string& by);  // requires mu_
    HttpResponse handleLease(const Json& body);
    HttpResponse handleRenew(const Json& body);
    HttpResponse handleResult(const Json& body);
    HttpResponse notLeader() const;  // requires mu_

    // replicated mode
    bool replicated() const { return static_cast<bool>(opt_.eventLog); }
    void tailLoop();
    void apply(const LogEvent& e);                      // requires mu_
    void requeueAllJudging();                           // requires mu_
    bool waitApplied(std::unique_lock<std::mutex>& lock, uint64_t offset);
    // Appends the verdict and waits until it is applied. Returns true if it was recorded
    // (false: fenced, i.e. we lost leadership, or the log is unreachable).
    bool commitVerdict(uint64_t id, const JudgeResult& result, const std::string& by, int attempts);
    Json toJson(const Submission& s) const;

    ProblemSet problems_;
    std::vector<Language> languages_;
    ServiceOptions opt_;
    std::chrono::steady_clock::time_point startTime_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stopping_ = false;
    uint64_t nextId_ = 1;
    std::deque<uint64_t> queue_;
    std::map<uint64_t, std::shared_ptr<Submission>> submissions_;
    std::deque<uint64_t> finishedOrder_;
    size_t judging_ = 0;
    uint64_t judged_ = 0;
    std::map<std::string, uint64_t> verdictCounts_;
    std::deque<double> recentLatencyMs_;  // submit -> verdict, last 1000
    std::vector<std::thread> workers_;
    std::thread reaper_;
    uint64_t nextToken_ = 1;
    uint64_t leasesGranted_ = 0, leasesExpired_ = 0, staleResults_ = 0;
    std::map<std::string, std::chrono::steady_clock::time_point> remoteWorkers_;  // last contact

    std::atomic<bool> leader_{true};   // non-replicated mode: always the leader
    std::atomic<bool> paused_{false};
    std::thread tailer_;
    std::condition_variable appliedCv_;
    uint64_t applied_ = 0;             // next log offset to apply
    uint64_t epoch_ = 0;               // epoch of the current leader (per the log)
    std::string leaderId_, leaderAddr_;
    uint64_t myClaim_ = 0;             // epoch we last claimed
    uint64_t myEpoch_ = 0;             // epoch we lead in (valid while leader_)
    std::chrono::steady_clock::time_point leaderSeen_, lastOwnEvent_;
    uint64_t fencedEvents_ = 0;
};

std::string webUiHtml();

}  // namespace gavel
