// gavel-bench: load-test a running gavel-server.
//
//   gavel-bench [--host 127.0.0.1] [--port 8080] [--count 200] [--concurrency 16]
//               [--problem a-plus-b] [--lang python] [--file examples/ab_ac.py]
//
// Each client thread submits, then polls until the verdict arrives. Reports throughput,
// end-to-end latency percentiles and the verdict distribution.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "gavel/http.h"
#include "gavel/json.h"

using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
    std::string host = "127.0.0.1", problem = "a-plus-b", lang = "python", file = "examples/ab_ac.py";
    int port = 8080, count = 200, concurrency = 16;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) std::exit(2);
            return argv[++i];
        };
        if (a == "--host") host = next();
        else if (a == "--port") port = std::stoi(next());
        else if (a == "--count") count = std::stoi(next());
        else if (a == "--concurrency") concurrency = std::stoi(next());
        else if (a == "--problem") problem = next();
        else if (a == "--lang") lang = next();
        else if (a == "--file") file = next();
        else {
            std::cerr << "unknown option " << a << "\n";
            return 2;
        }
    }
    std::ifstream in(file);
    if (!in) {
        std::cerr << "cannot read " << file << "\n";
        return 2;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string body =
        gavel::Json(gavel::Json::Object{{"problem", problem}, {"language", lang}, {"source", ss.str()}}).dump();

    std::atomic<int> next{0};
    std::mutex mu;
    std::vector<double> latencies;
    std::map<std::string, int> verdicts;
    int rejected = 0, errors = 0;

    const auto t0 = Clock::now();
    std::vector<std::thread> threads;
    for (int c = 0; c < concurrency; ++c) {
        threads.emplace_back([&] {
            while (next++ < count) {
                const auto s = Clock::now();
                try {
                    auto [status, resp] = gavel::httpCall(host, static_cast<uint16_t>(port), "POST", "/api/submissions", body);
                    if (status == 503) {
                        std::lock_guard lock(mu);
                        ++rejected;
                        continue;
                    }
                    if (status != 202) throw std::runtime_error("submit returned " + std::to_string(status) + ": " + resp);
                    const int64_t id = gavel::Json::parse(resp).getInt("id");
                    std::string verdict;
                    while (true) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        auto [st, r] = gavel::httpCall(host, static_cast<uint16_t>(port), "GET",
                                                       "/api/submissions/" + std::to_string(id));
                        const gavel::Json j = gavel::Json::parse(r);
                        if (j.getString("status") == "done") {
                            verdict = j.getString("verdict");
                            break;
                        }
                    }
                    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - s).count();
                    std::lock_guard lock(mu);
                    latencies.push_back(ms);
                    ++verdicts[verdict];
                } catch (const std::exception& e) {
                    std::lock_guard lock(mu);
                    if (errors++ == 0) std::cerr << "error: " << e.what() << "\n";
                }
            }
        });
    }
    for (auto& t : threads) t.join();
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();

    std::sort(latencies.begin(), latencies.end());
    auto pct = [&](double p) {
        return latencies.empty() ? 0.0 : latencies[static_cast<size_t>(p * static_cast<double>(latencies.size() - 1))];
    };
    std::printf("%zu submissions judged in %.2f s  ->  %.1f submissions/s  (%d clients, %s/%s)\n", latencies.size(), secs,
                static_cast<double>(latencies.size()) / secs, concurrency, problem.c_str(), lang.c_str());
    std::printf("end-to-end latency: p50 %.0f ms, p90 %.0f ms, p99 %.0f ms, max %.0f ms\n", pct(0.5), pct(0.9), pct(0.99),
                pct(1.0));
    std::printf("verdicts:");
    for (const auto& [v, n] : verdicts) std::printf(" %s=%d", v.c_str(), n);
    std::printf("   rejected(queue full)=%d errors=%d\n", rejected, errors);
    return errors == 0 ? 0 : 1;
}
