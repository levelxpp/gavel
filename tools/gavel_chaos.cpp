// gavel-chaos: distributed judging under worker crashes (one process, loopback).
//
// Starts a coordinator with no local workers and three worker nodes, submits a stream of
// submissions with known verdicts, and every few seconds crashes a random node mid-job and
// starts a replacement. At the end every submission must have exactly one verdict, and it must
// be the right one.
//
//   gavel-chaos [--submissions 300] [--crash-every-ms 3000] [--lease-ms 1500] [--problems DIR]

#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "gavel/http.h"
#include "gavel/json.h"
#include "gavel/remote_worker.h"
#include "gavel/sandbox.h"
#include "gavel/service.h"

using namespace gavel;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
    int submissions = 300, crashEveryMs = 3000;
    int64_t leaseMs = 1500;
    std::string problemsDir = "problems";
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i], v = argv[i + 1];
        if (a == "--submissions") submissions = std::stoi(v);
        else if (a == "--crash-every-ms") crashEveryMs = std::stoi(v);
        else if (a == "--lease-ms") leaseMs = std::stoll(v);
        else if (a == "--problems") problemsDir = v;
    }
    std::string why;
    if (!sandboxSupported(&why)) {
        std::cerr << "cannot create sandboxes: " << why << "\n";
        return 1;
    }
    const auto root = std::filesystem::temp_directory_path() / ("gavel-chaos-" + std::to_string(::getpid()));

    ServiceOptions so;
    so.workDir = root / "coordinator";
    so.workers = 0;
    so.leaseMs = leaseMs;
    so.maxQueue = static_cast<size_t>(submissions) + 10;
    JudgeService service(ProblemSet::load(problemsDir), detectLanguages(), so);
    service.start();
    HttpServer::Options ho;
    ho.port = 0;
    ho.threads = 32;
    HttpServer http(ho, [&](const HttpRequest& r) { return service.handle(r); });
    http.start();

    int generation = 0;
    auto makeNode = [&](int slotIndex) {
        RemoteWorkerOptions o;
        o.coordinatorPort = http.port();
        o.name = "node-" + std::to_string(slotIndex) + "." + std::to_string(++generation);
        o.slots = 2;
        o.workDir = root / o.name;
        o.firstSandboxUid = static_cast<uid_t>(61000 + 100 * slotIndex);
        o.pollWaitMs = 1000;
        auto w = std::make_unique<RemoteWorker>(ProblemSet::load(problemsDir), detectLanguages(), o);
        w->start();
        return w;
    };
    std::vector<std::unique_ptr<RemoteWorker>> nodes;
    for (int i = 0; i < 3; ++i) nodes.push_back(makeNode(i));

    // Programs with known verdicts on a-plus-b.
    const std::vector<std::pair<std::string, std::string>> programs = {
        {"a, b = map(int, input().split())\nprint(a + b)\n", "AC"},
        {"a, b = map(int, input().split())\nprint(a - b)\n", "WA"},
        {"a, b = map(int, input().split())\nprint(a // 0)\n", "RE"},
        {"print(\"unclosed\"\n", "CE"},
        {"while True:\n    pass\n", "TLE"},
    };
    std::map<uint64_t, std::string> expected;
    const auto t0 = Clock::now();
    for (int i = 0; i < submissions; ++i) {
        const auto& [src, want] = programs[static_cast<size_t>(i) % programs.size()];
        expected[service.submit("a-plus-b", "python", src)] = want;
    }

    std::mt19937 rng(42);
    int crashes = 0;
    auto lastCrash = Clock::now();
    while (true) {
        const Json st = service.statsJson();
        if (st.getInt("judged") >= submissions) break;
        if (Clock::now() - lastCrash > std::chrono::milliseconds(crashEveryMs)) {
            const int victim = static_cast<int>(rng() % nodes.size());
            nodes[static_cast<size_t>(victim)]->crash();  // dies mid-job: no renewals, no results
            nodes[static_cast<size_t>(victim)] = makeNode(victim);
            ++crashes;
            lastCrash = Clock::now();
            std::cout << "crashed a node (" << crashes << "), judged so far: " << st.getInt("judged") << "/"
                      << submissions << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();

    int wrong = 0, missing = 0;
    for (const auto& [id, want] : expected) {
        const Json j = service.submissionJson(id);
        if (j.getString("status") != "done") ++missing;
        else if (j.getString("verdict") != want) {
            ++wrong;
            std::cout << "  #" << id << ": got " << j.getString("verdict") << ", want " << want << " ("
                      << j.getString("message") << ")\n";
        }
    }
    const Json st = service.statsJson();
    std::cout << "\nsubmissions:              " << submissions << "\n"
              << "node crashes:             " << crashes << "\n"
              << "leases granted / expired: " << st.getInt("leases_granted") << " / " << st.getInt("leases_expired") << "\n"
              << "stale results rejected:   " << st.getInt("stale_results_rejected") << "\n"
              << "judged (exactly once):    " << st.getInt("judged") << "\n"
              << "missing verdicts:         " << missing << "\n"
              << "wrong verdicts:           " << wrong << "\n"
              << "throughput:               " << submissions / secs << " submissions/s\n";
    for (auto& n : nodes) n->stop();
    http.stop();
    service.stop();
    std::filesystem::remove_all(root);
    return (wrong == 0 && missing == 0 && st.getInt("judged") == submissions) ? 0 : 1;
}
