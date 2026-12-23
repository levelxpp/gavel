// gavel-judge: judge one source file against a problem, locally (no server).
//
//   gavel-judge --problems ./problems --problem a-plus-b --lang cpp examples/ab_ac.cpp [--all-tests] [--json]

#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "gavel/judge.h"
#include "gavel/json.h"

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    std::string problemsDir = "problems", problemId, lang, file;
    bool allTests = false, asJson = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << a << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--problems") problemsDir = next();
        else if (a == "--problem") problemId = next();
        else if (a == "--lang") lang = next();
        else if (a == "--all-tests") allTests = true;
        else if (a == "--json") asJson = true;
        else if (!a.empty() && a[0] != '-') file = a;
        else {
            std::cerr << "unknown option " << a << "\n";
            return 2;
        }
    }
    if (problemId.empty() || file.empty()) {
        std::cerr << "usage: gavel-judge --problems DIR --problem ID [--lang cpp|python] [--all-tests] [--json] FILE\n";
        return 2;
    }
    if (lang.empty()) lang = fs::path(file).extension() == ".py" ? "python" : "cpp";

    try {
        const gavel::Problem problem = gavel::loadProblem(fs::path(problemsDir) / problemId);
        std::ifstream in(file, std::ios::binary);
        if (!in) throw std::runtime_error("cannot read " + file);
        std::stringstream src;
        src << in.rdbuf();

        gavel::JudgeOptions opt;
        opt.workDir = fs::temp_directory_path() / ("gavel-judge-" + std::to_string(::getpid()));
        opt.stopOnFirstFailure = !allTests;
        gavel::Judge judge(opt, gavel::detectLanguages());
        const gavel::JudgeResult r = judge.judge(problem, lang, src.str());
        std::error_code ec;
        fs::remove_all(opt.workDir, ec);

        if (asJson) {
            gavel::Json::Array tests;
            for (const auto& t : r.tests) {
                tests.push_back(gavel::Json::Object{{"name", t.name}, {"verdict", gavel::verdictCode(t.verdict)},
                                                    {"time_ms", t.timeMs}, {"memory_kb", t.memoryKb}, {"message", t.message}});
            }
            std::cout << gavel::Json(gavel::Json::Object{{"verdict", gavel::verdictCode(r.verdict)},
                                                         {"time_ms", r.timeMs},
                                                         {"memory_kb", r.memoryKb},
                                                         {"passed", r.testsPassed},
                                                         {"total", r.testsTotal},
                                                         {"message", r.message},
                                                         {"compile_output", r.compileOutput},
                                                         {"tests", tests}})
                             .dump(true)
                      << "\n";
        } else {
            std::printf("%s - %s  (%d/%d tests, %lld ms, %.1f MB)\n", gavel::verdictCode(r.verdict),
                        gavel::verdictName(r.verdict), r.testsPassed, r.testsTotal, static_cast<long long>(r.timeMs),
                        static_cast<double>(r.memoryKb) / 1024);
            if (!r.message.empty()) std::printf("  %s\n", r.message.c_str());
            for (const auto& t : r.tests) {
                std::printf("  test %-4s %-4s %6lld ms %8.1f MB  %s\n", t.name.c_str(), gavel::verdictCode(t.verdict),
                            static_cast<long long>(t.timeMs), static_cast<double>(t.memoryKb) / 1024, t.message.c_str());
            }
            if (r.verdict == gavel::Verdict::CompilationError) std::printf("%s\n", r.compileOutput.c_str());
        }
        return r.verdict == gavel::Verdict::Accepted ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 2;
    }
}
