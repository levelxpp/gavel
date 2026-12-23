#include "gavel/service.h"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace gavel {
namespace {

HttpResponse json(int status, const Json& body) { return {status, "application/json", body.dump()}; }
HttpResponse error(int status, const std::string& msg) { return json(status, Json::Object{{"error", msg}}); }

const char* stateName(int s) {
    switch (s) {
        case 0: return "queued";
        case 1: return "judging";
        default: return "done";
    }
}

double ms(std::chrono::steady_clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

}  // namespace

Json judgeResultToJson(const JudgeResult& r) {
    Json::Array tests;
    for (const auto& t : r.tests) {
        tests.push_back(Json::Object{{"name", t.name}, {"verdict", verdictCode(t.verdict)}, {"time_ms", t.timeMs},
                                     {"memory_kb", t.memoryKb}, {"message", t.message}});
    }
    return Json::Object{{"verdict", verdictCode(r.verdict)}, {"time_ms", r.timeMs},       {"memory_kb", r.memoryKb},
                        {"tests_passed", r.testsPassed},     {"tests_total", r.testsTotal}, {"compile_output", r.compileOutput},
                        {"message", r.message},              {"tests", tests}};
}

namespace {
Verdict verdictFromCode(const std::string& code) {
    for (int v = 0; v <= static_cast<int>(Verdict::InternalError); ++v) {
        if (code == verdictCode(static_cast<Verdict>(v))) return static_cast<Verdict>(v);
    }
    throw std::invalid_argument("unknown verdict '" + code + "'");
}
}  // namespace

JudgeResult judgeResultFromJson(const Json& j) {
    if (!j.isObject() || !j["verdict"].isString()) throw std::invalid_argument("result must have a verdict");
    JudgeResult r;
    r.verdict = verdictFromCode(j.getString("verdict"));
    r.timeMs = j.getInt("time_ms");
    r.memoryKb = j.getInt("memory_kb");
    r.testsPassed = static_cast<int>(j.getInt("tests_passed"));
    r.testsTotal = static_cast<int>(j.getInt("tests_total"));
    r.compileOutput = j.getString("compile_output");
    r.message = j.getString("message");
    if (j["tests"].isArray()) {
        for (const auto& t : j["tests"].asArray()) {
            TestResult tr;
            tr.name = t.getString("name");
            tr.verdict = verdictFromCode(t.getString("verdict"));
            tr.timeMs = t.getInt("time_ms");
            tr.memoryKb = t.getInt("memory_kb");
            tr.message = t.getString("message");
            r.tests.push_back(std::move(tr));
        }
    }
    return r;
}

JudgeService::JudgeService(ProblemSet problems, std::vector<Language> languages, ServiceOptions options)
    : problems_(std::move(problems)), languages_(std::move(languages)), opt_(std::move(options)) {}

JudgeService::~JudgeService() { stop(); }

void JudgeService::start() {
    startTime_ = std::chrono::steady_clock::now();
    std::filesystem::create_directories(opt_.workDir);
    // workers = 0 makes a pure coordinator: every submission is judged by remote worker nodes.
    if (replicated()) {
        leader_ = false;  // until our claim wins in the log
        leaderSeen_ = lastOwnEvent_ = std::chrono::steady_clock::now();
        tailer_ = std::thread([this] { tailLoop(); });
    }
    for (size_t i = 0; i < opt_.workers; ++i) workers_.emplace_back([this, i] { workerLoop(i); });
    reaper_ = std::thread([this] { reaperLoop(); });
}

void JudgeService::stop() {
    {
        std::lock_guard lock(mu_);
        if (stopping_) return;
        stopping_ = true;
    }
    cv_.notify_all();
    appliedCv_.notify_all();
    if (tailer_.joinable()) tailer_.join();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
    workers_.clear();
    if (reaper_.joinable()) reaper_.join();
}

uint64_t JudgeService::submit(const std::string& problemId, const std::string& language, const std::string& source) {
    if (!problems_.find(problemId)) throw std::invalid_argument("unknown problem '" + problemId + "'");
    if (std::none_of(languages_.begin(), languages_.end(), [&](const Language& l) { return l.id == language; })) {
        throw std::invalid_argument("unsupported language '" + language + "'");
    }
    if (source.empty()) throw std::invalid_argument("source is empty");
    if (source.size() > opt_.maxSourceBytes) throw std::invalid_argument("source is larger than 64 KB");

    if (replicated()) {
        uint64_t epoch;
        {
            std::lock_guard lock(mu_);
            if (stopping_) throw std::overflow_error("judge is shutting down");
            if (!leader_) throw NotLeaderError(leaderAddr_);
            if (queue_.size() >= opt_.maxQueue) throw std::overflow_error("queue is full, try again later");
            epoch = myEpoch_;
        }
        uint64_t offset;
        try {
            offset = opt_.eventLog->append(Json(Json::Object{{"t", "sub"},
                                                             {"by", opt_.coordinatorId},
                                                             {"epoch", epoch},
                                                             {"problem", problemId},
                                                             {"language", language},
                                                             {"source", source}})
                                               .dump());
        } catch (const std::exception&) {
            throw std::overflow_error("event log unavailable, try again");
        }
        std::unique_lock lock(mu_);
        // Durable only once replayed: if our event was fenced (a newer leader claimed first),
        // it never happened, and the client must retry on the new leader.
        if (!waitApplied(lock, offset) || !submissions_.count(offset + 1)) throw NotLeaderError(leaderAddr_);
        return offset + 1;  // ids are log offsets + 1: unique across every coordinator ever
    }

    auto s = std::make_shared<Submission>();
    s->problemId = problemId;
    s->language = language;
    s->source = source;
    s->created = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(mu_);
        if (stopping_) throw std::overflow_error("judge is shutting down");
        if (queue_.size() >= opt_.maxQueue) throw std::overflow_error("queue is full, try again later");
        s->id = nextId_++;
        submissions_[s->id] = s;
        queue_.push_back(s->id);
    }
    cv_.notify_all();  // local workers, the reaper and long-polling remote leases share this cv
    return s->id;
}

void JudgeService::workerLoop(size_t slot) {
    JudgeOptions jo;
    jo.workDir = opt_.workDir / ("slot-" + std::to_string(slot));
    jo.sandboxUid = opt_.firstSandboxUid + static_cast<uid_t>(slot);
    Judge judge(jo, languages_);

    while (true) {
        std::shared_ptr<Submission> s;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this] { return stopping_ || (!queue_.empty() && leader_); });
            if (stopping_) return;
            s = submissions_.at(queue_.front());
            queue_.pop_front();
            s->state = State::Judging;
            s->started = std::chrono::steady_clock::now();
            ++judging_;
        }

        ++s->attempts;
        const auto problem = problems_.find(s->problemId);
        JudgeResult result = judge.judge(*problem, s->language, s->source);

        if (replicated()) {
            commitVerdict(s->id, result, opt_.coordinatorId + "/local-" + std::to_string(slot), s->attempts);
            continue;
        }
        std::lock_guard lock(mu_);
        finish(*s, std::move(result), "local-" + std::to_string(slot));
    }
}

void JudgeService::finish(Submission& s, JudgeResult result, const std::string& by) {
    s.result = std::move(result);
    s.state = State::Done;
    s.judgedBy = by;
    s.leaseToken = 0;
    s.finished = std::chrono::steady_clock::now();
    s.source.clear();  // no longer needed; keeps memory bounded
    --judging_;
    ++judged_;
    ++verdictCounts_[verdictCode(s.result.verdict)];
    recentLatencyMs_.push_back(ms(s.finished - s.created));
    if (recentLatencyMs_.size() > 1000) recentLatencyMs_.pop_front();
    finishedOrder_.push_back(s.id);
    while (finishedOrder_.size() > opt_.maxStoredResults) {
        submissions_.erase(finishedOrder_.front());
        finishedOrder_.pop_front();
    }
}

// ------------------------------------------------------------------ remote workers

void JudgeService::reaperLoop() {
    std::unique_lock lock(mu_);
    while (!stopping_) {
        cv_.wait_for(lock, std::chrono::milliseconds(100));
        const auto now = std::chrono::steady_clock::now();
        bool requeued = false;
        for (auto& [id, s] : submissions_) {
            if (s->state != State::Judging || s->leaseToken == 0 || s->leaseExpiry > now) continue;
            // The worker holding this job stopped renewing it (crashed, hung or cut off).
            ++leasesExpired_;
            s->leaseToken = 0;  // its token is now stale: a late result is rejected
            --judging_;
            if (s->attempts >= opt_.maxAttempts) {
                JudgeResult r;
                r.verdict = Verdict::InternalError;
                r.message = "lost by " + std::to_string(s->attempts) + " workers";
                ++judging_;  // finish() decrements
                if (replicated()) {
                    s->committing = true;
                    const uint64_t sid = id;
                    const int attempts = s->attempts;
                    std::thread([this, sid, r, attempts] { commitVerdict(sid, r, "coordinator", attempts); }).detach();
                    continue;
                }
                finish(*s, std::move(r), "coordinator");
            } else {
                s->state = State::Queued;
                queue_.push_front(id);  // retry first: it has waited longest
                requeued = true;
            }
        }
        if (requeued) cv_.notify_all();
    }
}

HttpResponse JudgeService::handleLease(const Json& body) {
    const std::string worker = body.getString("worker");
    if (worker.empty() || worker.size() > 100) return error(400, "missing worker name");
    const int64_t max = std::clamp<int64_t>(body.getInt("max", 1), 1, 64);
    const int64_t waitMs = std::clamp<int64_t>(body.getInt("wait_ms", 0), 0, 4000);
    std::set<std::string> has;  // problems the worker has locally (empty = all)
    if (body["problems"].isArray()) {
        for (const auto& p : body["problems"].asArray())
            if (p.isString()) has.insert(p.asString());
    }
    std::unique_lock lock(mu_);
    if (!leader_) return notLeader();
    remoteWorkers_[worker] = std::chrono::steady_clock::now();
    auto eligible = [&] {
        for (uint64_t id : queue_)
            if (has.empty() || has.count(submissions_.at(id)->problemId)) return true;
        return false;
    };
    // Long-poll: hold the request until there is work (or the wait ends).
    cv_.wait_for(lock, std::chrono::milliseconds(waitMs), [&] { return stopping_ || !leader_ || eligible(); });
    if (!leader_) return notLeader();
    Json::Array jobs;
    const auto now = std::chrono::steady_clock::now();
    for (auto it = queue_.begin(); it != queue_.end() && static_cast<int64_t>(jobs.size()) < max && !stopping_;) {
        auto& s = submissions_.at(*it);
        if (!has.empty() && !has.count(s->problemId)) {
            ++it;
            continue;
        }
        s->state = State::Judging;
        if (s->attempts == 0) s->started = now;
        ++s->attempts;
        s->leaseToken = (myEpoch_ << 40) | nextToken_++;  // unique across coordinator epochs
        s->leaseWorker = worker;
        s->leaseExpiry = now + std::chrono::milliseconds(opt_.leaseMs);
        ++judging_;
        ++leasesGranted_;
        jobs.push_back(Json::Object{{"id", static_cast<int64_t>(s->id)},
                                    {"token", static_cast<int64_t>(s->leaseToken)},
                                    {"problem", s->problemId},
                                    {"language", s->language},
                                    {"source", s->source},
                                    {"lease_ms", opt_.leaseMs}});
        it = queue_.erase(it);
    }
    return json(200, Json::Object{{"jobs", jobs}});
}

HttpResponse JudgeService::handleRenew(const Json& body) {
    const std::string worker = body.getString("worker");
    Json::Array renewed, lost;
    std::lock_guard lock(mu_);
    if (!leader_) return notLeader();
    const auto now = std::chrono::steady_clock::now();
    remoteWorkers_[worker] = now;
    if (body["jobs"].isArray()) {
        for (const auto& j : body["jobs"].asArray()) {
            const auto id = static_cast<uint64_t>(j.getInt("id"));
            const auto token = static_cast<uint64_t>(j.getInt("token"));
            auto it = submissions_.find(id);
            if (it != submissions_.end() && it->second->state == State::Judging && it->second->leaseToken == token) {
                it->second->leaseExpiry = now + std::chrono::milliseconds(opt_.leaseMs);
                renewed.push_back(static_cast<int64_t>(id));
            } else {
                lost.push_back(static_cast<int64_t>(id));
            }
        }
    }
    return json(200, Json::Object{{"renewed", renewed}, {"lost", lost}});
}

HttpResponse JudgeService::handleResult(const Json& body) {
    const std::string worker = body.getString("worker");
    const auto id = static_cast<uint64_t>(body.getInt("id"));
    const auto token = static_cast<uint64_t>(body.getInt("token"));
    JudgeResult result;
    try {
        result = judgeResultFromJson(body["result"]);
    } catch (const std::invalid_argument& e) {
        return error(400, e.what());
    }
    int attempts = 0;
    {
        std::lock_guard lock(mu_);
        if (!leader_) return notLeader();
        remoteWorkers_[worker] = std::chrono::steady_clock::now();
        auto it = submissions_.find(id);
        if (it == submissions_.end() || it->second->state != State::Judging || it->second->leaseToken == 0 ||
            it->second->leaseToken != token) {
            ++staleResults_;  // fenced: the lease expired and the job moved on (or is already done)
            return json(409, Json::Object{{"accepted", false}, {"reason", "stale lease token"}});
        }
        if (!replicated()) {
            finish(*it->second, std::move(result), worker);
            return json(200, Json::Object{{"accepted", true}});
        }
        it->second->leaseToken = 0;  // no second result for this lease while we commit
        it->second->committing = true;
        attempts = it->second->attempts;
    }
    if (commitVerdict(id, result, worker, attempts)) return json(200, Json::Object{{"accepted", true}});
    return json(409, Json::Object{{"accepted", false}, {"reason", "verdict not recorded (leadership lost)"}});
}

HttpResponse JudgeService::notLeader() const {
    return json(503, Json::Object{{"error", "not leader"}, {"leader", leaderAddr_}});
}

// ------------------------------------------------------------------ replicated coordinators

bool JudgeService::waitApplied(std::unique_lock<std::mutex>& lock, uint64_t offset) {
    return appliedCv_.wait_for(lock, std::chrono::seconds(10), [&] { return stopping_ || applied_ > offset; }) &&
           applied_ > offset;
}

bool JudgeService::commitVerdict(uint64_t id, const JudgeResult& result, const std::string& by, int attempts) {
    uint64_t epoch;
    {
        std::lock_guard lock(mu_);
        epoch = myEpoch_;
    }
    bool ok = false;
    try {
        const uint64_t off = opt_.eventLog->append(Json(Json::Object{{"t", "done"},
                                                                     {"by", opt_.coordinatorId},
                                                                     {"epoch", epoch},
                                                                     {"id", id},
                                                                     {"judged_by", by},
                                                                     {"attempts", attempts},
                                                                     {"result", judgeResultToJson(result)}})
                                                       .dump());
        std::unique_lock lock(mu_);
        if (waitApplied(lock, off)) {
            auto it = submissions_.find(id);
            ok = it != submissions_.end() && it->second->state == State::Done && it->second->judgedBy == by;
        }
    } catch (const std::exception&) {
    }
    std::lock_guard lock(mu_);
    auto it = submissions_.find(id);
    if (!ok && it != submissions_.end() && it->second->state == State::Judging && it->second->committing) {
        // Not recorded: judge it again (on whoever is leader by then).
        it->second->committing = false;
        it->second->state = State::Queued;
        --judging_;
        queue_.push_front(id);
        cv_.notify_all();
    }
    return ok;
}

void JudgeService::requeueAllJudging() {
    for (auto& [id, s] : submissions_) {
        if (s->state != State::Judging) continue;
        s->state = State::Queued;
        s->leaseToken = 0;
        s->committing = false;
        --judging_;
        queue_.push_front(id);
    }
    cv_.notify_all();
}

void JudgeService::apply(const LogEvent& e) {
    Json ev;
    try {
        ev = Json::parse(e.data);
    } catch (const JsonError&) {
        return;
    }
    const std::string t = ev.getString("t"), by = ev.getString("by");
    const auto epoch = static_cast<uint64_t>(ev.getInt("epoch"));
    const auto now = std::chrono::steady_clock::now();

    if (t == "claim") {
        if (epoch <= epoch_) {
            ++fencedEvents_;  // lost the race: an equal or newer claim came first
            return;
        }
        epoch_ = epoch;
        leaderId_ = by;
        leaderAddr_ = ev.getString("addr");
        leaderSeen_ = now;
        const bool mine = by == opt_.coordinatorId && epoch == myClaim_;
        if (mine) {
            leader_ = true;
            myEpoch_ = epoch;
            lastOwnEvent_ = now;
            requeueAllJudging();  // anything the previous leader had leased is re-judged
        } else if (leader_) {
            leader_ = false;  // deposed
            requeueAllJudging();
        }
        return;
    }
    if (epoch != epoch_ || by != leaderId_) {
        ++fencedEvents_;  // written by a coordinator that is no longer the leader: never happened
        return;
    }
    leaderSeen_ = now;
    if (by == opt_.coordinatorId) lastOwnEvent_ = now;
    if (t == "sub") {
        auto s = std::make_shared<Submission>();
        s->id = e.offset + 1;
        s->problemId = ev.getString("problem");
        s->language = ev.getString("language");
        s->source = ev.getString("source");
        s->created = now;
        submissions_[s->id] = s;
        queue_.push_back(s->id);
        cv_.notify_all();
    } else if (t == "done") {
        auto it = submissions_.find(static_cast<uint64_t>(ev.getInt("id")));
        if (it == submissions_.end() || it->second->state == State::Done) return;
        Submission& s = *it->second;
        JudgeResult r;
        try {
            r = judgeResultFromJson(ev["result"]);
        } catch (const std::invalid_argument&) {
            return;
        }
        if (s.state == State::Queued) {
            queue_.erase(std::remove(queue_.begin(), queue_.end(), s.id), queue_.end());
            ++judging_;  // finish() decrements
            s.started = now;
        }
        s.attempts = static_cast<int>(ev.getInt("attempts"));
        s.committing = false;
        finish(s, std::move(r), ev.getString("judged_by"));
    }
}

void JudgeService::tailLoop() {
    auto lastBeat = std::chrono::steady_clock::now() - std::chrono::hours(1);
    auto lastClaim = lastBeat;
    while (true) {
        {
            std::lock_guard lock(mu_);
            if (stopping_) return;
        }
        if (paused_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        std::vector<LogEvent> events;
        try {
            uint64_t from;
            {
                std::lock_guard lock(mu_);
                from = applied_;
            }
            events = opt_.eventLog->read(from);
        } catch (const std::exception&) {
        }
        bool claim = false, beat = false;
        uint64_t claimEpoch = 0, beatEpoch = 0;
        {
            std::lock_guard lock(mu_);
            for (const auto& e : events) {
                if (e.offset < applied_) continue;
                apply(e);
                applied_ = e.offset + 1;
            }
            if (!events.empty()) appliedCv_.notify_all();
            const auto now = std::chrono::steady_clock::now();
            const auto failover = std::chrono::milliseconds(opt_.failoverMs);
            if (leader_) {
                if (now - lastOwnEvent_ > failover) {
                    // Our own heartbeats are not getting through: others will take over, so stop
                    // handing out work now rather than after we are fenced.
                    leader_ = false;
                    requeueAllJudging();
                } else if (now - lastBeat >= std::chrono::milliseconds(opt_.heartbeatMs)) {
                    beat = true;
                    beatEpoch = myEpoch_;
                }
            } else if (events.empty() && (epoch_ == 0 || now - leaderSeen_ > failover) && now - lastClaim > failover) {
                claim = true;  // no leader yet, or the leader went silent
                claimEpoch = myClaim_ = epoch_ + 1;
            }
        }
        try {
            if (beat) {
                lastBeat = std::chrono::steady_clock::now();
                opt_.eventLog->append(
                    Json(Json::Object{{"t", "hb"}, {"by", opt_.coordinatorId}, {"epoch", beatEpoch}}).dump());
            }
            if (claim) {
                lastClaim = std::chrono::steady_clock::now();
                opt_.eventLog->append(Json(Json::Object{{"t", "claim"},
                                                        {"by", opt_.coordinatorId},
                                                        {"epoch", claimEpoch},
                                                        {"addr", opt_.advertise}})
                                          .dump());
            }
        } catch (const std::exception&) {
        }
        if (events.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

Json JudgeService::toJson(const Submission& s) const {
    Json::Object o{{"id", static_cast<int64_t>(s.id)},
                   {"problem", s.problemId},
                   {"language", s.language},
                   {"status", stateName(static_cast<int>(s.state))}};
    if (s.state == State::Queued) {
        const auto it = std::find(queue_.begin(), queue_.end(), s.id);
        o["queue_position"] = static_cast<int64_t>(it - queue_.begin() + 1);
    }
    if (s.state == State::Done) {
        const JudgeResult& r = s.result;
        o["verdict"] = verdictCode(r.verdict);
        o["verdict_name"] = verdictName(r.verdict);
        o["time_ms"] = r.timeMs;
        o["memory_kb"] = r.memoryKb;
        o["tests_passed"] = r.testsPassed;
        o["tests_total"] = r.testsTotal;
        o["message"] = r.message;
        if (!r.compileOutput.empty()) o["compile_output"] = r.compileOutput;
        Json::Array tests;
        for (const auto& t : r.tests) {
            tests.push_back(Json::Object{{"name", t.name}, {"verdict", verdictCode(t.verdict)}, {"time_ms", t.timeMs},
                                         {"memory_kb", t.memoryKb}, {"message", t.message}});
        }
        o["tests"] = tests;
        o["judged_by"] = s.judgedBy;
        o["attempts"] = s.attempts;
        o["queue_wait_ms"] = ms(s.started - s.created);
        o["judge_ms"] = ms(s.finished - s.started);
    }
    return o;
}

Json JudgeService::submissionJson(uint64_t id) const {
    std::lock_guard lock(mu_);
    auto it = submissions_.find(id);
    return it == submissions_.end() ? Json() : toJson(*it->second);
}

Json JudgeService::statsJson() const {
    std::lock_guard lock(mu_);
    std::vector<double> lat(recentLatencyMs_.begin(), recentLatencyMs_.end());
    std::sort(lat.begin(), lat.end());
    auto pct = [&](double p) { return lat.empty() ? 0.0 : lat[static_cast<size_t>(p * static_cast<double>(lat.size() - 1))]; };
    Json::Object verdicts;
    for (const auto& [k, v] : verdictCounts_) verdicts[k] = static_cast<int64_t>(v);
    return Json::Object{{"workers", static_cast<int64_t>(workers_.size())},
                        {"queued", static_cast<int64_t>(queue_.size())},
                        {"judging", static_cast<int64_t>(judging_)},
                        {"judged", static_cast<int64_t>(judged_)},
                        {"verdicts", verdicts},
                        {"remote_workers", static_cast<int64_t>(remoteWorkers_.size())},
                        {"role", leader_ ? "leader" : "standby"},
                        {"epoch", static_cast<int64_t>(epoch_)},
                        {"leader", leaderAddr_},
                        {"fenced_events", static_cast<int64_t>(fencedEvents_)},
                        {"leases_granted", static_cast<int64_t>(leasesGranted_)},
                        {"leases_expired", static_cast<int64_t>(leasesExpired_)},
                        {"stale_results_rejected", static_cast<int64_t>(staleResults_)},
                        {"latency_ms_p50", pct(0.5)},
                        {"latency_ms_p99", pct(0.99)},
                        {"uptime_s", ms(std::chrono::steady_clock::now() - startTime_) / 1000.0}};
}

HttpResponse JudgeService::handle(const HttpRequest& req) {
    const std::string& p = req.path;
    const bool get = req.method == "GET";

    if (p == "/" && get) return {200, "text/html; charset=utf-8", webUiHtml()};
    if (p == "/api/health" && get) return json(200, Json::Object{{"ok", true}});
    if (p == "/api/stats" && get) return json(200, statsJson());
    if (p == "/api/languages" && get) {
        Json::Array a;
        for (const auto& l : languages_) a.push_back(Json::Object{{"id", l.id}, {"name", l.name}});
        return json(200, a);
    }
    if (p == "/api/problems" && get) {
        Json::Array a;
        for (const auto& pr : problems_.all()) {
            a.push_back(Json::Object{{"id", pr->id},
                                     {"title", pr->title},
                                     {"time_limit_ms", pr->timeLimitMs},
                                     {"memory_limit_mb", pr->memoryLimitMb},
                                     {"tests", static_cast<int64_t>(pr->tests.size())}});
        }
        return json(200, a);
    }
    if (p.rfind("/api/problems/", 0) == 0 && get) {
        const auto pr = problems_.find(p.substr(14));
        if (!pr) return error(404, "no such problem");
        return json(200, Json::Object{{"id", pr->id},
                                      {"title", pr->title},
                                      {"statement", pr->statement},
                                      {"time_limit_ms", pr->timeLimitMs},
                                      {"memory_limit_mb", pr->memoryLimitMb},
                                      {"checker", pr->checker},
                                      {"tests", static_cast<int64_t>(pr->tests.size())}});
    }
    if (p == "/api/submissions") {
        if (req.method != "POST") return error(405, "use POST");
        Json body;
        try {
            body = Json::parse(req.body);
        } catch (const JsonError& e) {
            return error(400, e.what());
        }
        if (!body.isObject() || !body["problem"].isString() || !body["language"].isString() || !body["source"].isString()) {
            return error(400, "expected {\"problem\": string, \"language\": string, \"source\": string}");
        }
        try {
            const uint64_t id = submit(body["problem"].asString(), body["language"].asString(), body["source"].asString());
            Json out = submissionJson(id);
            return json(202, out);
        } catch (const NotLeaderError& e) {
            return json(503, Json::Object{{"error", "not leader"}, {"leader", e.leader}});
        } catch (const std::invalid_argument& e) {
            return error(400, e.what());
        } catch (const std::overflow_error& e) {
            return error(503, e.what());
        }
    }
    if (p.rfind("/api/workers/", 0) == 0) {
        if (req.method != "POST") return error(405, "use POST");
        Json body;
        try {
            body = Json::parse(req.body);
        } catch (const JsonError& e) {
            return error(400, e.what());
        }
        if (!body.isObject()) return error(400, "expected a JSON object");
        if (p == "/api/workers/lease") return handleLease(body);
        if (p == "/api/workers/renew") return handleRenew(body);
        if (p == "/api/workers/result") return handleResult(body);
        return error(404, "not found");
    }
    if (p.rfind("/api/submissions/", 0) == 0 && get) {
        const std::string idStr = p.substr(17);
        if (idStr.empty() || idStr.size() > 18 || !std::all_of(idStr.begin(), idStr.end(), ::isdigit)) {
            return error(400, "bad submission id");
        }
        Json s = submissionJson(std::stoull(idStr));
        if (s.isNull()) return error(404, "no such submission");
        return json(200, s);
    }
    return error(404, "not found");
}

}  // namespace gavel
