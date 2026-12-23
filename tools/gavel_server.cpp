// gavel-server: the judge as an HTTP service.
//
//   gavel-server [--host 127.0.0.1] [--port 8080] [--problems ./problems] [--workers N]
//                [--work-dir /tmp/gavel-work] [--max-queue 1000] [--http-threads 8] [--lease-ms 10000]
//
// --workers 0 makes a pure coordinator: remote gavel-worker nodes do all the judging.
//
// Replicated coordinators: --kestrel H:P,H:P,... --id NAME [--advertise HOST:PORT] stores all
// state in a Kestrel event log; run 2+ coordinators with different --id for automatic failover.

#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <iostream>
#include <string>
#include <thread>

#include "gavel/event_log.h"
#include "gavel/http.h"
#include "gavel/sandbox.h"
#include "gavel/service.h"

int main(int argc, char** argv) {
    std::string host = "127.0.0.1", problemsDir = "problems", workDir = "/tmp/gavel-work";
    int port = 8080;
    size_t workers = std::max(1u, std::thread::hardware_concurrency());
    size_t maxQueue = 1000, httpThreads = 8;
    int64_t leaseMs = 10000;
    std::string kestrelList, coordId = "coordinator", advertise, topic = "gavel-events";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << a << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--host") host = next();
        else if (a == "--port") port = std::stoi(next());
        else if (a == "--problems") problemsDir = next();
        else if (a == "--workers") workers = std::stoul(next());
        else if (a == "--work-dir") workDir = next();
        else if (a == "--max-queue") maxQueue = std::stoul(next());
        else if (a == "--http-threads") httpThreads = std::stoul(next());
        else if (a == "--lease-ms") leaseMs = std::stoll(next());
        else if (a == "--kestrel") kestrelList = next();
        else if (a == "--id") coordId = next();
        else if (a == "--advertise") advertise = next();
        else if (a == "--topic") topic = next();
        else {
            std::cerr << "usage: gavel-server [--host H] [--port P] [--problems DIR] [--workers N] [--work-dir DIR]"
                         " [--max-queue N] [--http-threads N] [--lease-ms N]\n"
                         "       [--kestrel H:P,... --id NAME [--advertise H:P] [--topic T]]\n";
            return 2;
        }
    }

    std::string why;
    if (workers > 0 && !gavel::sandboxSupported(&why)) {
        std::cerr << "fatal: cannot create sandboxes here: " << why << "\n";
        return 1;
    }

    // Block SIGINT/SIGTERM in all threads and wait for them synchronously below.
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    signal(SIGPIPE, SIG_IGN);

    try {
        gavel::ProblemSet problems = gavel::ProblemSet::load(problemsDir);
        auto languages = gavel::detectLanguages();
        gavel::ServiceOptions so;
        so.workDir = workDir;
        so.workers = workers;
        so.maxQueue = maxQueue;
        so.leaseMs = leaseMs;
        if (!kestrelList.empty()) {
            std::vector<std::pair<std::string, uint16_t>> brokers;
            size_t pos = 0;
            while (pos < kestrelList.size()) {
                size_t comma = kestrelList.find(',', pos);
                if (comma == std::string::npos) comma = kestrelList.size();
                const std::string item = kestrelList.substr(pos, comma - pos);
                const auto colon = item.rfind(':');
                brokers.emplace_back(item.substr(0, colon), static_cast<uint16_t>(std::stoi(item.substr(colon + 1))));
                pos = comma + 1;
            }
            so.eventLog = std::make_shared<gavel::KestrelEventLog>(brokers, topic);
            so.coordinatorId = coordId;
            so.advertise = advertise.empty() ? host + ":" + std::to_string(port) : advertise;
        }
        gavel::JudgeService service(std::move(problems), languages, so);
        service.start();

        gavel::HttpServer::Options ho;
        ho.host = host;
        ho.port = static_cast<uint16_t>(port);
        ho.threads = httpThreads;
        gavel::HttpServer http(ho, [&](const gavel::HttpRequest& r) { return service.handle(r); });
        http.start();

        std::cout << "Gavel listening on http://" << host << ":" << http.port() << "  (" << workers << " workers, "
                  << (::geteuid() == 0 ? "root mode: dedicated sandbox uids" : "rootless mode: user namespaces") << ")"
                  << std::endl;
        std::cout << "languages:";
        for (const auto& l : languages) std::cout << " " << l.id;
        std::cout << std::endl;

        int sig = 0;
        sigwait(&sigs, &sig);
        std::cout << "\nshutting down..." << std::endl;
        http.stop();
        service.stop();
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
