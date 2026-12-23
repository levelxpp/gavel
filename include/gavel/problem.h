#pragma once
// Problems live in a directory:
//
//   problems/<id>/problem.json   {"title": "A + B", "time_limit_ms": 1000, "memory_limit_mb": 256,
//                                 "checker": "tokens" | "lines" | "float:1e-6"}
//   problems/<id>/statement.md   (optional)
//   problems/<id>/tests/1.in, 1.out, 2.in, 2.out, ...
//
// Test files are never mounted into the sandbox: inputs are passed on stdin and expected
// outputs only ever exist on the judge side.

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gavel {

struct TestCase {
    std::string name;
    std::filesystem::path input;
    std::filesystem::path expected;
};

struct Problem {
    std::string id;
    std::string title;
    std::string statement;
    int64_t timeLimitMs = 1000;
    int64_t memoryLimitMb = 256;
    int64_t outputLimitMb = 64;
    std::string checker = "tokens";
    std::vector<TestCase> tests;
};

// Loads one problem directory. Throws std::runtime_error with a clear message if invalid.
Problem loadProblem(const std::filesystem::path& dir);

class ProblemSet {
public:
    // Loads every sub-directory of `root` that contains a problem.json.
    static ProblemSet load(const std::filesystem::path& root);
    std::shared_ptr<const Problem> find(const std::string& id) const;
    std::vector<std::shared_ptr<const Problem>> all() const;
    size_t size() const { return problems_.size(); }

private:
    std::map<std::string, std::shared_ptr<const Problem>> problems_;
};

// ---- output checking ----

struct CheckResult {
    bool accepted = false;
    std::string message;  // why it was rejected, e.g. "token 3: expected '5', got '6'"
};

// checker: "tokens" (whitespace-insensitive), "lines" (line by line, trailing spaces ignored),
// or "float:EPS" (tokens; numbers equal within absolute or relative error EPS).
CheckResult checkOutput(const std::string& checker, const std::string& expected, const std::string& actual);

}  // namespace gavel
