#include "gavel/problem.h"
#include "test_framework.h"

using namespace gavel;

TEST(checker_tokens_ignores_whitespace) {
    CHECK(checkOutput("tokens", "1 2\n3\n", "1\n2 3").accepted);
    CHECK(checkOutput("tokens", "7\n", "7").accepted);
    const auto r = checkOutput("tokens", "1 2 3", "1 2 4");
    CHECK(!r.accepted);
    CHECK(contains(r.message, "token 3"));
    CHECK(!checkOutput("tokens", "1 2", "1").accepted);
    CHECK(!checkOutput("tokens", "1", "1 2").accepted);
}

TEST(checker_lines_compares_line_by_line) {
    CHECK(checkOutput("lines", "a b\nc\n", "a b  \nc\n\n\n").accepted);  // trailing spaces/blank lines ok
    CHECK(!checkOutput("lines", "a b\nc\n", "a\nb c\n").accepted);
    CHECK(checkOutput("lines", "x\r\ny\r\n", "x\ny").accepted);
}

TEST(checker_float_tolerance) {
    CHECK(checkOutput("float:1e-6", "3.141592654", "3.1415926").accepted);
    CHECK(checkOutput("float:1e-6", "1000000.0", "1000000.5").accepted);  // relative error 5e-7
    CHECK(!checkOutput("float:1e-6", "3.141592654", "3.14").accepted);
    CHECK(checkOutput("float:1e-6", "yes 2.0", "yes 2").accepted);
    CHECK(!checkOutput("float:1e-6", "yes", "no").accepted);
    CHECK(!checkOutput("float:1e-6", "1.0", "nan").accepted);
}

TEST(problem_set_loads_sample_problems) {
    const ProblemSet set = ProblemSet::load(std::string(GAVEL_SOURCE_DIR) + "/problems");
    CHECK(set.size() >= 4);
    const auto p = set.find("a-plus-b");
    CHECK(p != nullptr);
    CHECK_EQ(p->tests.front().name, std::string("1"));
    CHECK(p->timeLimitMs > 0);
    CHECK(set.find("nope") == nullptr);
    const auto c = set.find("circle-area");
    CHECK(c->checker.rfind("float:", 0) == 0);
}

TEST(problem_loader_rejects_bad_problems) {
    TempDir dir;
    const auto p = dir.path() / "bad-problem";
    std::filesystem::create_directories(p / "tests");
    spit(p / "problem.json", R"({"time_limit_ms": 1000})");
    CHECK_THROWS(loadProblem(p), std::runtime_error);  // no tests
    spit(p / "tests" / "1.in", "1");
    CHECK_THROWS(loadProblem(p), std::runtime_error);  // missing .out
    spit(p / "tests" / "1.out", "1");
    CHECK_EQ(loadProblem(p).tests.size(), 1u);
    spit(p / "problem.json", R"({"checker": "regex"})");
    CHECK_THROWS(loadProblem(p), std::runtime_error);
    spit(p / "problem.json", R"({"time_limit_ms": 0})");
    CHECK_THROWS(loadProblem(p), std::runtime_error);
}
