#pragma once
// Small JSON value type with a strict parser and a serializer (no external dependencies).

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace gavel {

struct JsonError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Json {
public:
    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json>;

    Json() : v_(nullptr) {}
    Json(std::nullptr_t) : v_(nullptr) {}
    Json(bool b) : v_(b) {}
    Json(int n) : v_(static_cast<double>(n)) {}
    Json(int64_t n) : v_(static_cast<double>(n)) {}
    Json(uint64_t n) : v_(static_cast<double>(n)) {}
    Json(double d) : v_(d) {}
    Json(const char* s) : v_(std::string(s)) {}
    Json(std::string s) : v_(std::move(s)) {}
    Json(Array a) : v_(std::make_shared<Array>(std::move(a))) {}
    Json(Object o) : v_(std::make_shared<Object>(std::move(o))) {}

    static Json parse(const std::string& text, size_t maxDepth = 64);
    std::string dump(bool pretty = false) const;

    bool isNull() const { return std::holds_alternative<std::nullptr_t>(v_); }
    bool isBool() const { return std::holds_alternative<bool>(v_); }
    bool isNumber() const { return std::holds_alternative<double>(v_); }
    bool isString() const { return std::holds_alternative<std::string>(v_); }
    bool isArray() const { return std::holds_alternative<std::shared_ptr<Array>>(v_); }
    bool isObject() const { return std::holds_alternative<std::shared_ptr<Object>>(v_); }

    bool asBool() const;
    double asNumber() const;
    int64_t asInt() const;
    const std::string& asString() const;
    const Array& asArray() const;
    const Object& asObject() const;

    // Object helpers
    bool has(const std::string& key) const;
    const Json& operator[](const std::string& key) const;  // null Json if missing
    std::string getString(const std::string& key, const std::string& def = "") const;
    int64_t getInt(const std::string& key, int64_t def = 0) const;

private:
    void dumpTo(std::string& out, bool pretty, int indent) const;
    std::variant<std::nullptr_t, bool, double, std::string, std::shared_ptr<Array>, std::shared_ptr<Object>> v_;
};

std::string jsonEscape(const std::string& s);

}  // namespace gavel
