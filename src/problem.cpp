#include "gavel/problem.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "gavel/json.h"

namespace gavel {
namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + p.string());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// "2" < "10": numeric names sort numerically, others alphabetically.
bool naturalLess(const std::string& a, const std::string& b) {
    const bool an = !a.empty() && std::all_of(a.begin(), a.end(), ::isdigit);
    const bool bn = !b.empty() && std::all_of(b.begin(), b.end(), ::isdigit);
    if (an && bn) return a.size() != b.size() ? a.size() < b.size() : a < b;
    if (an != bn) return an;
    return a < b;
}

bool validId(const std::string& id) {
    return !id.empty() && id.size() <= 64 &&
           std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
}

std::vector<std::string> tokenize(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        size_t j = i;
        while (j < s.size() && !std::isspace(static_cast<unsigned char>(s[j]))) ++j;
        if (j > i) out.emplace_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> lines;
    std::string cur;
    for (char c : s) {
        if (c == '\n') {
            lines.push_back(cur);
            cur.clear();
        } else if (c != '\r') {
            cur += c;
        }
    }
    lines.push_back(cur);
    for (auto& l : lines) {
        while (!l.empty() && (l.back() == ' ' || l.back() == '\t')) l.pop_back();
    }
    while (!lines.empty() && lines.back().empty()) lines.pop_back();
    return lines;
}

std::string shorten(const std::string& s) { return s.size() > 40 ? s.substr(0, 37) + "..." : s; }

bool parseDouble(const std::string& s, double& out) {
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return end && *end == '\0' && std::isfinite(out);
}

}  // namespace

Problem loadProblem(const fs::path& dir) {
    Problem p;
    p.id = dir.filename().string();
    if (!validId(p.id)) throw std::runtime_error("invalid problem id '" + p.id + "'");
    const Json meta = Json::parse(readFile(dir / "problem.json"));
    p.title = meta.getString("title", p.id);
    p.timeLimitMs = meta.getInt("time_limit_ms", 1000);
    p.memoryLimitMb = meta.getInt("memory_limit_mb", 256);
    p.outputLimitMb = meta.getInt("output_limit_mb", 64);
    p.checker = meta.getString("checker", "tokens");
    if (p.timeLimitMs <= 0 || p.timeLimitMs > 60000) throw std::runtime_error(p.id + ": time_limit_ms out of range");
    if (p.memoryLimitMb < 16 || p.memoryLimitMb > 4096) throw std::runtime_error(p.id + ": memory_limit_mb out of range");
    if (p.checker != "tokens" && p.checker != "lines" && p.checker.rfind("float:", 0) != 0) {
        throw std::runtime_error(p.id + ": unknown checker '" + p.checker + "'");
    }
    if (fs::exists(dir / "statement.md")) p.statement = readFile(dir / "statement.md");

    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(dir / "tests")) {
        if (e.path().extension() == ".in") names.push_back(e.path().stem().string());
    }
    std::sort(names.begin(), names.end(), naturalLess);
    for (const auto& n : names) {
        const fs::path out = dir / "tests" / (n + ".out");
        if (!fs::exists(out)) throw std::runtime_error(p.id + ": test " + n + " has no .out file");
        p.tests.push_back({n, dir / "tests" / (n + ".in"), out});
    }
    if (p.tests.empty()) throw std::runtime_error(p.id + ": no tests");
    return p;
}

ProblemSet ProblemSet::load(const fs::path& root) {
    ProblemSet set;
    for (const auto& e : fs::directory_iterator(root)) {
        if (e.is_directory() && fs::exists(e.path() / "problem.json")) {
            auto p = std::make_shared<Problem>(loadProblem(e.path()));
            set.problems_[p->id] = std::move(p);
        }
    }
    return set;
}

std::shared_ptr<const Problem> ProblemSet::find(const std::string& id) const {
    auto it = problems_.find(id);
    return it == problems_.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<const Problem>> ProblemSet::all() const {
    std::vector<std::shared_ptr<const Problem>> out;
    for (const auto& [id, p] : problems_) out.push_back(p);
    return out;
}

CheckResult checkOutput(const std::string& checker, const std::string& expected, const std::string& actual) {
    if (checker == "lines") {
        const auto e = splitLines(expected), a = splitLines(actual);
        for (size_t i = 0; i < std::max(e.size(), a.size()); ++i) {
            const std::string ev = i < e.size() ? e[i] : "<end of output>";
            const std::string av = i < a.size() ? a[i] : "<end of output>";
            if (ev != av) {
                return {false, "line " + std::to_string(i + 1) + ": expected '" + shorten(ev) + "', got '" + shorten(av) + "'"};
            }
        }
        return {true, ""};
    }

    double eps = -1;
    if (checker.rfind("float:", 0) == 0) eps = std::strtod(checker.c_str() + 6, nullptr);
    const auto e = tokenize(expected), a = tokenize(actual);
    for (size_t i = 0; i < std::max(e.size(), a.size()); ++i) {
        if (i >= a.size()) return {false, "output ended early: expected " + std::to_string(e.size()) + " tokens, got " + std::to_string(a.size())};
        if (i >= e.size()) return {false, "extra output after token " + std::to_string(e.size())};
        if (e[i] == a[i]) continue;
        double ev, av;
        if (eps >= 0 && parseDouble(e[i], ev) && parseDouble(a[i], av)) {
            const double diff = std::fabs(ev - av);
            if (diff <= eps || diff <= eps * std::fabs(ev)) continue;
        }
        return {false, "token " + std::to_string(i + 1) + ": expected '" + shorten(e[i]) + "', got '" + shorten(a[i]) + "'"};
    }
    return {true, ""};
}

}  // namespace gavel
