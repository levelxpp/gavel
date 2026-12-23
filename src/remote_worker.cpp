#include "gavel/remote_worker.h"

#include <algorithm>
#include <chrono>
#include <iostream>

#include "gavel/http.h"
#include "gavel/json.h"
#include "gavel/service.h"

namespace gavel {

RemoteWorker::RemoteWorker(ProblemSet problems, std::vector<Language> languages, RemoteWorkerOptions options)
    : problems_(std::move(problems)), languages_(std::move(languages)), opt_(std::move(options)) {
    coords_ = opt_.coordinators;
    if (coords_.empty()) coords_.emplace_back(opt_.coordinatorHost, opt_.coordinatorPort);
}

std::pair<int, std::string> RemoteWorker::callLeader(const std::string& path, const std::string& body, int timeoutMs) {
    std::string lastError = "no coordinator";
    for (size_t tries = 0; tries < coords_.size() * 2; ++tries) {
        const size_t i = current_ % coords_.size();
        try {
            auto [status, text] = httpCall(coords_[i].first, coords_[i].second, "POST", path, body, timeoutMs);
            if (status != 503) return {status, text};
            // Not the leader (or the queue/log is busy). Follow the hint if it names one we know.
            const Json j = Json::parse(text);
            const std::string hint = j.getString("leader");
            bool moved = false;
            for (size_t k = 0; k < coords_.size() && !hint.empty(); ++k) {
                if (coords_[k].first + ":" + std::to_string(coords_[k].second) == hint && k != i) {
                    current_ = k;
                    moved = true;
                }
            }
            if (!moved) current_ = i + 1;
            lastError = "HTTP 503";
        } catch (const std::exception& e) {
            current_ = i + 1;  // unreachable: try the next coordinator
            lastError = e.what();
        }
    }
    throw std::runtime_error(lastError);
}

RemoteWorker::~RemoteWorker() { stop(); }

void RemoteWorker::start() {
    running_ = true;
    std::filesystem::create_directories(opt_.workDir);
    for (size_t i = 0; i < opt_.slots; ++i) threads_.emplace_back([this, i] { slotLoop(i); });
    threads_.emplace_back([this] { renewLoop(); });
}

void RemoteWorker::stop() {
    running_ = false;
    for (auto& t : threads_)
        if (t.joinable()) t.join();
    threads_.clear();
}

void RemoteWorker::crash() {
    crashed_ = true;
    stop();
}

void RemoteWorker::slotLoop(size_t slot) {
    JudgeOptions jo;
    jo.workDir = opt_.workDir / ("slot-" + std::to_string(slot));
    jo.sandboxUid = opt_.firstSandboxUid + static_cast<uid_t>(slot);
    Judge judge(jo, languages_);
    Json::Array have;
    for (const auto& p : problems_.all()) have.push_back(p->id);

    while (running_) {
        Json job;
        try {
            const std::string req = Json(Json::Object{{"worker", opt_.name},
                                                      {"max", 1},
                                                      {"wait_ms", opt_.pollWaitMs},
                                                      {"problems", have}})
                                        .dump();
            auto [status, body] = callLeader("/api/workers/lease", req, static_cast<int>(opt_.pollWaitMs) + 5000);
            if (status != 200) throw std::runtime_error("lease: HTTP " + std::to_string(status));
            const Json resp = Json::parse(body);
            if (!resp["jobs"].isArray() || resp["jobs"].asArray().empty()) continue;
            job = resp["jobs"].asArray().front();
        } catch (const std::exception&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));  // coordinator unreachable
            continue;
        }
        const int64_t id = job.getInt("id"), token = job.getInt("token");
        leaseMs_ = std::max<int64_t>(30, job.getInt("lease_ms", 10000));
        {
            std::lock_guard lock(mu_);
            active_[id] = token;
        }
        JudgeResult result;
        if (const auto problem = problems_.find(job.getString("problem"))) {
            result = judge.judge(*problem, job.getString("language"), job.getString("source"));
        } else {
            result.message = "problem not available on worker " + opt_.name;
        }
        {
            std::lock_guard lock(mu_);
            active_.erase(id);
        }
        if (crashed_) return;  // a dead node reports nothing
        const std::string req = Json(Json::Object{{"worker", opt_.name},
                                                  {"id", id},
                                                  {"token", token},
                                                  {"result", judgeResultToJson(result)}})
                                    .dump();
        for (int attempt = 0; attempt < 20 && !crashed_; ++attempt) {  // retry through failovers; 409 is final
            try {
                auto [status, body] = callLeader("/api/workers/result", req, 15000);
                if (status == 200) ++judged_;
                else ++rejected_;
                break;
            } catch (const std::exception&) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }
    }
}

void RemoteWorker::renewLoop() {
    auto last = std::chrono::steady_clock::now();
    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (crashed_) return;
        if (std::chrono::steady_clock::now() - last < std::chrono::milliseconds(leaseMs_.load() / 4)) continue;
        last = std::chrono::steady_clock::now();
        Json::Array jobs;
        {
            std::lock_guard lock(mu_);
            for (const auto& [id, token] : active_) jobs.push_back(Json::Object{{"id", id}, {"token", token}});
        }
        if (jobs.empty()) continue;
        try {
            callLeader("/api/workers/renew", Json(Json::Object{{"worker", opt_.name}, {"jobs", jobs}}).dump(), 3000);
        } catch (const std::exception&) {
        }
    }
}

}  // namespace gavel
