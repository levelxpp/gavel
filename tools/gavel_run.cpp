// gavel-run: run any command inside a Gavel sandbox and print what happened.
//
//   gavel-run [--time-ms 1000] [--wall-ms 5000] [--mem-mb 256] [--procs 1] [--output-mb 64]
//             [--box DIR] [--writable] [--stdin FILE] [--stdout FILE] [--stderr FILE] -- /abs/cmd args...
//
// Example: gavel-run -- /usr/bin/python3 -c "import os; print(os.listdir('/'))"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

#include "gavel/sandbox.h"

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    gavel::SandboxConfig cfg;
    cfg.boxDir = fs::current_path();
    int i = 1;
    auto value = [&](const char* name) -> std::string {
        if (i + 1 >= argc) {
            std::cerr << "missing value for " << name << "\n";
            std::exit(2);
        }
        return argv[++i];
    };
    for (; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--") {
            ++i;
            break;
        } else if (a == "--time-ms") cfg.limits.cpuTimeMs = std::stoll(value("--time-ms"));
        else if (a == "--wall-ms") cfg.limits.wallTimeMs = std::stoll(value("--wall-ms"));
        else if (a == "--mem-mb") cfg.limits.memoryBytes = std::stoll(value("--mem-mb")) << 20;
        else if (a == "--procs") cfg.limits.maxProcesses = std::stoi(value("--procs"));
        else if (a == "--output-mb") cfg.limits.maxOutputBytes = std::stoll(value("--output-mb")) << 20;
        else if (a == "--box") cfg.boxDir = fs::absolute(value("--box"));
        else if (a == "--writable") cfg.boxWritable = true;
        else if (a == "--stdin") cfg.stdinPath = value("--stdin");
        else if (a == "--stdout") cfg.stdoutPath = value("--stdout");
        else if (a == "--stderr") cfg.stderrPath = value("--stderr");
        else {
            std::cerr << "unknown option " << a << "\n";
            return 2;
        }
    }
    for (; i < argc; ++i) cfg.argv.push_back(argv[i]);
    if (cfg.argv.empty()) {
        std::cerr << "usage: gavel-run [options] -- /absolute/path/to/program [args...]\n";
        return 2;
    }
    std::string why;
    if (!gavel::sandboxSupported(&why)) {
        std::cerr << "sandbox not supported here: " << why << "\n";
        return 1;
    }
    cfg.env = {"PATH=/usr/local/bin:/usr/bin:/bin", "HOME=/tmp", "LANG=C.UTF-8"};

    const fs::path work = fs::temp_directory_path() / ("gavel-run-" + std::to_string(::getpid()));
    fs::create_directories(work);
    cfg.workRoot = work;
    // Unless redirected, capture output to files and print it afterwards.
    const bool showOut = cfg.stdoutPath.empty(), showErr = cfg.stderrPath.empty();
    if (showOut) cfg.stdoutPath = work / "stdout";
    if (showErr) cfg.stderrPath = work / "stderr";
    const gavel::SandboxResult r = gavel::runSandboxed(cfg);
    auto dump = [](const fs::path& p, std::FILE* to) {
        if (std::FILE* f = std::fopen(p.c_str(), "rb")) {
            char buf[65536];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) std::fwrite(buf, 1, n, to);
            std::fclose(f);
        }
    };
    if (showOut) dump(cfg.stdoutPath, stdout);
    std::fflush(stdout);
    if (showErr) dump(cfg.stderrPath, stderr);
    std::error_code ec;
    fs::remove_all(work, ec);

    std::fprintf(stderr,
                 "\n[gavel] status=%s exit=%d signal=%d cpu=%lldms wall=%lldms peak_mem=%.1fMB%s%s\n",
                 gavel::toString(r.status), r.exitCode, r.signal, static_cast<long long>(r.cpuTimeMs),
                 static_cast<long long>(r.wallTimeMs), static_cast<double>(r.peakMemoryBytes) / (1 << 20),
                 r.error.empty() ? "" : " error=", r.error.c_str());
    return r.status == gavel::SandboxStatus::Ok ? 0 : 1;
}
