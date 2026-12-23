#pragma once
// Tiny dependency-free test framework.

#include <atomic>
#include <filesystem>
#include <random>
#include <sstream>
#include <string>
#include <vector>

struct TestCase {
    const char* name;
    void (*fn)();
};

std::vector<TestCase>& testRegistry();

struct TestRegistrar {
    TestRegistrar(const char* name, void (*fn)()) { testRegistry().push_back({name, fn}); }
};

struct CheckFailure {
    std::string message;
};

template <typename T>
std::string toStr(const T& v) {
    std::ostringstream os;
    os << v;
    return os.str();
}

#define TEST(name)                                         \
    static void name();                                    \
    static TestRegistrar registrar_##name(#name, &name);   \
    static void name()

#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (!(cond))                                                                                  \
            throw CheckFailure{std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": CHECK(" #cond \
                               ") failed"};                                                           \
    } while (0)

#define CHECK_EQ(a, b)                                                                                     \
    do {                                                                                                   \
        const auto va_ = (a);                                                                              \
        const auto vb_ = (b);                                                                              \
        if (!(va_ == vb_))                                                                                 \
            throw CheckFailure{std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #a " == " #b \
                               " failed (" + toStr(va_) + " vs " + toStr(vb_) + ")"};                      \
    } while (0)

// Runs `stmt`, expects an exception of type `Type`; `pred(e)` lets you inspect it.
#define CHECK_THROWS(stmt, Type)                                                                           \
    do {                                                                                                   \
        bool threw_ = false;                                                                               \
        try {                                                                                              \
            stmt;                                                                                          \
        } catch (const Type&) {                                                                            \
            threw_ = true;                                                                                 \
        }                                                                                                  \
        if (!threw_)                                                                                       \
            throw CheckFailure{std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": expected " #Type \
                               " from: " #stmt};                                                           \
    } while (0)

// A fresh temporary directory, removed when it goes out of scope.
class TempDir {
public:
    TempDir() {
        static std::atomic<int> counter{0};
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                ("gavel-test-" + std::to_string(rd()) + "-" + std::to_string(counter++));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

#include <fstream>
#include <sstream>

#ifndef GAVEL_SOURCE_DIR
#define GAVEL_SOURCE_DIR "."
#endif

inline std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

inline void spit(const std::filesystem::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::binary);
    out << s;
}

inline bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }
