#pragma once
// Compiles and runs a submission against every test of a problem, each step in a fresh
// sandbox, and produces a verdict.

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "gavel/problem.h"
#include "gavel/sandbox.h"

namespace gavel {

enum class Verdict {
    Accepted,             // AC
    WrongAnswer,          // WA
    TimeLimitExceeded,    // TLE
    MemoryLimitExceeded,  // MLE
    RuntimeError,         // RE
    OutputLimitExceeded,  // OLE
    CompilationError,     // CE
    InternalError,        // IE: the judge itself failed
};

const char* verdictCode(Verdict v);  // "AC", "WA", ...
const char* verdictName(Verdict v);  // "Accepted", ...

struct Language {
    std::string id;          // "cpp", "python"
    std::string name;        // "C++17 (g++ -O2)"
    std::string sourceFile;  // name inside /box
    std::vector<std::string> compile;  // empty = no compile step
    std::vector<std::string> run;
    int runProcesses = 1;
    std::string binary;  // compiled executable inside the box ("" for interpreted languages)
};

// Languages available on this machine (detected compilers/interpreters).
std::vector<Language> detectLanguages();

struct TestResult {
    std::string name;
    Verdict verdict = Verdict::InternalError;
    int64_t timeMs = 0;
    int64_t memoryKb = 0;
    std::string message;  // checker message, exit code, signal...
};

struct JudgeResult {
    Verdict verdict = Verdict::InternalError;
    int64_t timeMs = 0;    // max CPU time over tests
    int64_t memoryKb = 0;  // max peak memory over tests
    int testsPassed = 0;
    int testsTotal = 0;
    std::string compileOutput;
    std::string message;
    std::vector<TestResult> tests;
};

struct JudgeOptions {
    std::filesystem::path workDir;  // scratch space for this judge slot (created if missing)
    uid_t sandboxUid = 60000;       // unique per concurrent slot when running as root
    bool stopOnFirstFailure = true;
};

class Judge {
public:
    Judge(JudgeOptions options, std::vector<Language> languages);

    // Never throws: problems end up as InternalError with a message.
    JudgeResult judge(const Problem& problem, const std::string& languageId, const std::string& source);

    const std::vector<Language>& languages() const { return languages_; }

private:
    JudgeOptions opt_;
    std::vector<Language> languages_;
};

}  // namespace gavel
