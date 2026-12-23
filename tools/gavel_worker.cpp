// gavel-worker: a remote judging node. Pulls submissions from a gavel-server (the coordinator),
// judges them in local sandboxes and reports the verdicts back.
//
//   gavel-worker --coordinator HOST:PORT[,HOST:PORT...] [--name NAME] [--slots N] [--problems ./problems]
//                [--work-dir /tmp/gavel-node] [--first-uid 61000]
//
// Run the coordinator with `gavel-server --workers 0` to have every submission judged by nodes
// (or with local workers too: both pull from the same queue).

#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <iostream>
#include <string>
#include <thread>

#include "gavel/remote_worker.h"
#include "gavel/sandbox.h"

int main(int argc, char** argv) {
    gavel::RemoteWorkerOptions o;
    std::string problemsDir = "problems", coordinator;
    char host[256] = "node";
    ::gethostname(host, sizeof(host) - 1);
    o.name = std::string(host) + "-" + std::to_string(::getpid());
    o.slots = std::max(1u, std::thread::hardware_concurrency());
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << a << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--coordinator") coordinator = next();  // HOST:PORT, or a comma-separated list
        else if (a == "--name") o.name = next();
        else if (a == "--slots") o.slots = std::stoul(next());
        else if (a == "--problems") problemsDir = next();
        else if (a == "--work-dir") o.workDir = next();
        else if (a == "--first-uid") o.firstSandboxUid = static_cast<uid_t>(std::stoul(next()));
        else {
            std::cerr << "usage: gavel-worker --coordinator HOST:PORT [--name N] [--slots N] [--problems DIR]"
                         " [--work-dir DIR] [--first-uid UID]\n";
            return 2;
        }
    }
    size_t pos = 0;
    while (pos < coordinator.size()) {
        size_t comma = coordinator.find(',', pos);
        if (comma == std::string::npos) comma = coordinator.size();
        const std::string item = coordinator.substr(pos, comma - pos);
        const auto colon = item.rfind(':');
        if (colon == std::string::npos) break;
        o.coordinators.emplace_back(item.substr(0, colon), static_cast<uint16_t>(std::stoi(item.substr(colon + 1))));
        pos = comma + 1;
    }
    if (o.coordinators.empty()) {
        std::cerr << "--coordinator HOST:PORT[,HOST:PORT...] is required\n";
        return 2;
    }

    std::string why;
    if (!gavel::sandboxSupported(&why)) {
        std::cerr << "fatal: cannot create sandboxes here: " << why << "\n";
        return 1;
    }
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    signal(SIGPIPE, SIG_IGN);
    try {
        gavel::RemoteWorker worker(gavel::ProblemSet::load(problemsDir), gavel::detectLanguages(), o);
        worker.start();
        std::cout << "gavel-worker " << o.name << ": " << o.slots << " slots, pulling from " << coordinator << std::endl;
        int sig = 0;
        sigwait(&sigs, &sig);
        std::cout << "\nfinishing running jobs..." << std::endl;
        worker.stop();
        std::cout << "judged " << worker.judged() << " submissions" << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
