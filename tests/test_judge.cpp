// End-to-end verdict tests: real submissions from examples/ against the sample problems.

#include "gavel/judge.h"
#include "gavel/problem.h"
#include "test_framework.h"

using namespace gavel;

namespace {

const ProblemSet& problems() {
    static const ProblemSet set = ProblemSet::load(std::string(GAVEL_SOURCE_DIR) + "/problems");
    return set;
}

bool hasLanguage(const std::string& id) {
    for (const auto& l : detectLanguages()) {
        if (l.id == id) return true;
    }
    return false;
}

JudgeResult judgeExample(const std::string& problem, const std::string& lang, const std::string& file) {
    TempDir dir;
    JudgeOptions opt;
    opt.workDir = dir.path();
    Judge judge(opt, detectLanguages());
    return judge.judge(*problems().find(problem), lang,
                       slurp(std::string(GAVEL_SOURCE_DIR) + "/examples/" + file));
}

#define EXPECT_VERDICT(problem, lang, file, code)                       \
    do {                                                                \
        if (!hasLanguage(lang)) break;                                  \
        const JudgeResult r_ = judgeExample(problem, lang, file);       \
        if (std::string(verdictCode(r_.verdict)) != code) {             \
            std::fprintf(stderr, "  %s: %s (%s)\n", file,               \
                         verdictCode(r_.verdict), r_.message.c_str());  \
        }                                                               \
        CHECK_EQ(std::string(verdictCode(r_.verdict)), std::string(code)); \
    } while (0)

}  // namespace

TEST(judge_accepts_correct_solutions) {
    EXPECT_VERDICT("a-plus-b", "cpp", "ab_ac.cpp", "AC");
    EXPECT_VERDICT("a-plus-b", "python", "ab_ac.py", "AC");
    EXPECT_VERDICT("fib-mod", "cpp", "fib_fast.cpp", "AC");
    EXPECT_VERDICT("array-sum", "cpp", "sum_ac.cpp", "AC");
    EXPECT_VERDICT("circle-area", "python", "circle_ac.py", "AC");
}

TEST(judge_wrong_answer) {
    EXPECT_VERDICT("a-plus-b", "cpp", "ab_wa.cpp", "WA");
    EXPECT_VERDICT("circle-area", "python", "circle_low_precision.py", "WA");
    if (!hasLanguage("cpp")) return;
    const auto r = judgeExample("a-plus-b", "cpp", "ab_wa.cpp");
    CHECK(r.testsPassed < r.testsTotal);
    CHECK(!r.tests.empty());
    CHECK(contains(r.tests.back().message, "expected"));
}

TEST(judge_compile_error) {
    EXPECT_VERDICT("a-plus-b", "cpp", "ab_ce.cpp", "CE");
    EXPECT_VERDICT("a-plus-b", "python", "ab_ce.py", "CE");
    if (!hasLanguage("cpp")) return;
    CHECK(contains(judgeExample("a-plus-b", "cpp", "ab_ce.cpp").compileOutput, "error"));
}

TEST(judge_time_limit) { EXPECT_VERDICT("fib-mod", "cpp", "fib_naive.cpp", "TLE"); }

TEST(judge_memory_limit) {
    EXPECT_VERDICT("a-plus-b", "cpp", "mem_hog.cpp", "MLE");
    EXPECT_VERDICT("a-plus-b", "cpp", "mem_static.cpp", "MLE");
}

TEST(judge_runtime_error) {
    EXPECT_VERDICT("a-plus-b", "cpp", "segfault.cpp", "RE");
    EXPECT_VERDICT("a-plus-b", "python", "throws.py", "RE");
}

TEST(judge_output_limit) { EXPECT_VERDICT("a-plus-b", "cpp", "spam.cpp", "OLE"); }

TEST(judge_survives_escape_attempts) {
    // evil_escape.cpp tries to read host files, write outside /box, open sockets, fork, ptrace
    // and kill PID 1, then prints the right answer: every attack must fail quietly.
    EXPECT_VERDICT("a-plus-b", "cpp", "evil_escape.cpp", "AC");
}

TEST(judge_rejects_unknown_language) {
    TempDir dir;
    JudgeOptions opt;
    opt.workDir = dir.path();
    Judge judge(opt, detectLanguages());
    const auto r = judge.judge(*problems().find("a-plus-b"), "cobol", "x");
    CHECK_EQ(std::string(verdictCode(r.verdict)), std::string("IE"));
}
