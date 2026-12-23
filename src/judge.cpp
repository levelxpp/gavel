#include "gavel/judge.h"

#include <elf.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstring>
#include <fstream>
#include <sstream>

namespace gavel {
namespace fs = std::filesystem;

const char* verdictCode(Verdict v) {
    switch (v) {
        case Verdict::Accepted: return "AC";
        case Verdict::WrongAnswer: return "WA";
        case Verdict::TimeLimitExceeded: return "TLE";
        case Verdict::MemoryLimitExceeded: return "MLE";
        case Verdict::RuntimeError: return "RE";
        case Verdict::OutputLimitExceeded: return "OLE";
        case Verdict::CompilationError: return "CE";
        case Verdict::InternalError: return "IE";
    }
    return "?";
}

const char* verdictName(Verdict v) {
    switch (v) {
        case Verdict::Accepted: return "Accepted";
        case Verdict::WrongAnswer: return "Wrong Answer";
        case Verdict::TimeLimitExceeded: return "Time Limit Exceeded";
        case Verdict::MemoryLimitExceeded: return "Memory Limit Exceeded";
        case Verdict::RuntimeError: return "Runtime Error";
        case Verdict::OutputLimitExceeded: return "Output Limit Exceeded";
        case Verdict::CompilationError: return "Compilation Error";
        case Verdict::InternalError: return "Internal Error";
    }
    return "?";
}

namespace {

std::string firstExisting(std::initializer_list<const char*> paths) {
    for (const char* p : paths) {
        if (::access(p, X_OK) == 0) return p;
    }
    return "";
}

std::string readFile(const fs::path& p, size_t limit = SIZE_MAX) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return "";
    std::string s;
    char buf[65536];
    while (s.size() < limit) {
        in.read(buf, sizeof(buf));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        s.append(buf, static_cast<size_t>(got));
    }
    if (s.size() > limit) s.resize(limit);
    return s;
}

std::string truncateForDisplay(std::string s, size_t max = 8000) {
    if (s.size() > max) s = s.substr(0, max) + "\n... (truncated)";
    return s;
}

const std::vector<std::string> kEnv = {"PATH=/usr/local/bin:/usr/bin:/bin", "HOME=/tmp", "TMPDIR=/tmp",
                                       "LANG=C.UTF-8", "PYTHONDONTWRITEBYTECODE=1", "PYTHONHASHSEED=0"};

bool looksLikeOutOfMemory(const SandboxResult& r, const std::string& stderrText, int64_t memoryBytes) {
    return stderrText.find("std::bad_alloc") != std::string::npos ||
           stderrText.find("MemoryError") != std::string::npos ||
           stderrText.find("Cannot allocate memory") != std::string::npos ||
           r.peakMemoryBytes >= memoryBytes * 9 / 10;
}

// Memory a native executable needs before main() even starts: the sum of its loadable
// segments (code, data and zero-initialised globals). A program whose globals exceed the
// limit is killed by the kernel during execve with SIGSEGV, which would otherwise look like
// an ordinary crash, so it is detected here up front. Returns 0 if not a 64-bit ELF file.
uint64_t staticMemoryOfElf(const fs::path& binary) {
    std::ifstream in(binary, std::ios::binary);
    Elf64_Ehdr eh{};
    if (!in.read(reinterpret_cast<char*>(&eh), sizeof(eh))) return 0;
    if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_ident[EI_CLASS] != ELFCLASS64) return 0;
    if (eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum > 512) return 0;
    uint64_t total = 0;
    for (int i = 0; i < eh.e_phnum; ++i) {
        Elf64_Phdr ph{};
        in.seekg(static_cast<std::streamoff>(eh.e_phoff + static_cast<uint64_t>(i) * sizeof(Elf64_Phdr)));
        if (!in.read(reinterpret_cast<char*>(&ph), sizeof(ph))) return 0;
        if (ph.p_type == PT_LOAD) total += ph.p_memsz;
    }
    return total;
}

}  // namespace

std::vector<Language> detectLanguages() {
    std::vector<Language> langs;
    const std::string gpp = firstExisting({"/usr/bin/g++", "/usr/local/bin/g++"});
    if (!gpp.empty()) {
        langs.push_back({"cpp", "C++17 (g++ -O2)", "main.cpp",
                         {gpp, "-O2", "-std=gnu++17", "-pipe", "-o", "main", "main.cpp"},
                         {"/box/main"},
                         1, "main"});
    }
    const std::string py = firstExisting({"/usr/bin/python3", "/usr/local/bin/python3"});
    if (!py.empty()) {
        // "Compiling" checks the syntax up front, so syntax errors become CE instead of RE.
        langs.push_back({"python", "Python 3", "main.py",
                         {py, "-c", "import ast,sys; ast.parse(open('main.py').read(), 'main.py')"},
                         {py, "-B", "/box/main.py"},
                         1, ""});
    }
    return langs;
}

Judge::Judge(JudgeOptions options, std::vector<Language> languages)
    : opt_(std::move(options)), languages_(std::move(languages)) {}

JudgeResult Judge::judge(const Problem& problem, const std::string& languageId, const std::string& source) {
    JudgeResult res;
    res.testsTotal = static_cast<int>(problem.tests.size());
    try {
        auto lang = std::find_if(languages_.begin(), languages_.end(), [&](const Language& l) { return l.id == languageId; });
        if (lang == languages_.end()) {
            res.verdict = Verdict::InternalError;
            res.message = "unsupported language '" + languageId + "'";
            return res;
        }

        // Fresh, empty box for every submission.
        const fs::path box = opt_.workDir / "box";
        const fs::path io = opt_.workDir / "io";
        std::error_code ec;
        fs::remove_all(box, ec);
        fs::create_directories(box);
        fs::create_directories(io);
        ::chmod(box.c_str(), 0755);
        {
            std::ofstream src(box / lang->sourceFile, std::ios::binary);
            src << source;
        }

        SandboxConfig base;
        base.boxDir = box;
        base.workRoot = opt_.workDir;
        base.sandboxUid = opt_.sandboxUid;
        base.env = kEnv;

        // ---- compile ----
        if (!lang->compile.empty()) {
            SandboxConfig c = base;
            c.argv = lang->compile;
            c.boxWritable = true;
            c.stdoutPath = io / "compile.out";
            c.stderrPath = io / "compile.err";
            c.limits.cpuTimeMs = 15000;
            c.limits.wallTimeMs = 30000;
            c.limits.memoryBytes = 1024ll << 20;
            c.limits.maxProcesses = 32;
            c.limits.maxOutputBytes = 64ll << 20;
            const SandboxResult r = runSandboxed(c);
            res.compileOutput = truncateForDisplay(readFile(io / "compile.out", 16384) + readFile(io / "compile.err", 16384));
            if (r.status == SandboxStatus::SandboxError) {
                res.verdict = Verdict::InternalError;
                res.message = "sandbox error while compiling: " + r.error;
                return res;
            }
            if (r.status != SandboxStatus::Ok) {
                res.verdict = Verdict::CompilationError;
                if (r.status == SandboxStatus::CpuTimeLimit || r.status == SandboxStatus::WallTimeLimit) {
                    res.message = "compilation took too long";
                }
                return res;
            }
        }

        // ---- run every test ----
        res.verdict = Verdict::Accepted;
        const int64_t memoryBytes = problem.memoryLimitMb << 20;
        if (!lang->binary.empty()) {
            const uint64_t staticBytes = staticMemoryOfElf(box / lang->binary);
            if (staticBytes > static_cast<uint64_t>(memoryBytes)) {
                res.verdict = Verdict::MemoryLimitExceeded;
                res.memoryKb = static_cast<int64_t>(staticBytes / 1024);
                res.message = "global/static data needs " + std::to_string(staticBytes >> 20) + " MB, limit is " +
                              std::to_string(problem.memoryLimitMb) + " MB";
                return res;
            }
        }
        for (const auto& test : problem.tests) {
            SandboxConfig c = base;
            c.argv = lang->run;
            c.stdinPath = test.input;
            c.stdoutPath = io / "out.txt";
            c.stderrPath = io / "err.txt";
            c.limits.cpuTimeMs = problem.timeLimitMs;
            c.limits.wallTimeMs = problem.timeLimitMs * 2 + 1000;
            c.limits.memoryBytes = memoryBytes;
            c.limits.maxProcesses = lang->runProcesses;
            c.limits.maxOutputBytes = problem.outputLimitMb << 20;
            const SandboxResult r = runSandboxed(c);

            TestResult t;
            t.name = test.name;
            t.timeMs = r.cpuTimeMs;
            t.memoryKb = r.peakMemoryBytes / 1024;
            const std::string err = readFile(io / "err.txt", 65536);
            switch (r.status) {
                case SandboxStatus::Ok: {
                    const CheckResult chk = checkOutput(problem.checker, readFile(test.expected), readFile(io / "out.txt"));
                    t.verdict = chk.accepted ? Verdict::Accepted : Verdict::WrongAnswer;
                    t.message = chk.message;
                    break;
                }
                case SandboxStatus::CpuTimeLimit:
                case SandboxStatus::WallTimeLimit:
                    t.verdict = Verdict::TimeLimitExceeded;
                    if (r.status == SandboxStatus::WallTimeLimit) t.message = "wall-clock limit (program was blocked or sleeping)";
                    break;
                case SandboxStatus::OutputLimit:
                    t.verdict = Verdict::OutputLimitExceeded;
                    break;
                case SandboxStatus::Signaled:
                case SandboxStatus::NonZeroExit:
                    if (looksLikeOutOfMemory(r, err, memoryBytes)) {
                        t.verdict = Verdict::MemoryLimitExceeded;
                    } else {
                        t.verdict = Verdict::RuntimeError;
                        t.message = r.status == SandboxStatus::Signaled
                                        ? std::string("killed by signal ") + std::to_string(r.signal) + " (" + ::strsignal(r.signal) + ")"
                                        : "exit code " + std::to_string(r.exitCode);
                    }
                    break;
                case SandboxStatus::SandboxError:
                    // A static array larger than the memory limit makes execve itself fail.
                    if (r.error.find("execve: errno 12") != std::string::npos) {
                        t.verdict = Verdict::MemoryLimitExceeded;
                    } else {
                        t.verdict = Verdict::InternalError;
                        t.message = r.error;
                    }
                    break;
            }

            res.timeMs = std::max(res.timeMs, t.timeMs);
            res.memoryKb = std::max(res.memoryKb, t.memoryKb);
            if (t.verdict == Verdict::Accepted) ++res.testsPassed;
            const bool failed = t.verdict != Verdict::Accepted;
            if (failed && res.verdict == Verdict::Accepted) {
                res.verdict = t.verdict;
                res.message = "test " + t.name + (t.message.empty() ? "" : ": " + t.message);
            }
            res.tests.push_back(std::move(t));
            if (failed && opt_.stopOnFirstFailure) break;
        }
    } catch (const std::exception& e) {
        res.verdict = Verdict::InternalError;
        res.message = e.what();
    }
    return res;
}

}  // namespace gavel
