#pragma once
#include <filesystem>
#include <string>

#include "gavel/sandbox.h"
#include "test_framework.h"

inline std::string pythonPath() {
    for (const char* p : {"/usr/bin/python3", "/usr/local/bin/python3"}) {
        if (std::filesystem::exists(p)) return p;
    }
    return "";
}

inline std::string gppPath() {
    for (const char* p : {"/usr/bin/g++", "/usr/local/bin/g++"}) {
        if (std::filesystem::exists(p)) return p;
    }
    return "";
}

struct BoxRun {
    gavel::SandboxResult result;
    std::string out;
    std::string err;
};

// Runs `argv` inside a fresh sandbox whose /box holds `files`.
inline BoxRun runInBox(const std::vector<std::string>& argv, const std::vector<std::pair<std::string, std::string>>& files,
                       gavel::SandboxLimits limits = {}, const std::string& input = "", bool writable = false) {
    TempDir dir;
    const auto box = dir.path() / "box";
    const auto work = dir.path() / "work";
    std::filesystem::create_directories(box);
    std::filesystem::create_directories(work);
    std::filesystem::permissions(dir.path(), std::filesystem::perms::all);
    for (const auto& [name, content] : files) spit(box / name, content);
    spit(dir.path() / "in.txt", input);
    gavel::SandboxConfig cfg;
    cfg.argv = argv;
    cfg.env = {"PATH=/usr/bin:/bin", "HOME=/tmp"};
    cfg.boxDir = box;
    cfg.boxWritable = writable;
    cfg.stdinPath = dir.path() / "in.txt";
    cfg.stdoutPath = dir.path() / "out.txt";
    cfg.stderrPath = dir.path() / "err.txt";
    cfg.workRoot = work;
    cfg.limits = limits;
    BoxRun r;
    r.result = gavel::runSandboxed(cfg);
    r.out = slurp(cfg.stdoutPath);
    r.err = slurp(cfg.stderrPath);
    return r;
}

inline BoxRun runPython(const std::string& code, gavel::SandboxLimits limits = {}, const std::string& input = "") {
    if (limits.memoryBytes == (256ll << 20)) limits.memoryBytes = 512ll << 20;
    return runInBox({pythonPath(), "-B", "-S", "/box/t.py"}, {{"t.py", code}}, limits, input);
}
