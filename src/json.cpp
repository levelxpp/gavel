#include "gavel/json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace gavel {
namespace {

class Parser {
public:
    Parser(const std::string& s, size_t maxDepth) : s_(s), maxDepth_(maxDepth) {}

    Json parseDocument() {
        Json v = parseValue(0);
        skipWs();
        if (pos_ != s_.size()) error("trailing characters");
        return v;
    }

private:
    [[noreturn]] void error(const std::string& msg) const {
        throw JsonError("JSON " + msg + " at offset " + std::to_string(pos_));
    }
    void skipWs() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) ++pos_;
    }
    char peek() {
        skipWs();
        if (pos_ >= s_.size()) error("unexpected end");
        return s_[pos_];
    }
    void expectWord(const char* w) {
        for (const char* p = w; *p; ++p) {
            if (pos_ >= s_.size() || s_[pos_] != *p) error("invalid literal");
            ++pos_;
        }
    }

    Json parseValue(size_t depth) {
        if (depth > maxDepth_) error("nested too deeply");
        const char c = peek();
        if (c == '{') return parseObject(depth);
        if (c == '[') return parseArray(depth);
        if (c == '"') return Json(parseString());
        if (c == 't') { expectWord("true"); return Json(true); }
        if (c == 'f') { expectWord("false"); return Json(false); }
        if (c == 'n') { expectWord("null"); return Json(nullptr); }
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
        error("unexpected character");
    }

    Json parseObject(size_t depth) {
        ++pos_;  // {
        Json::Object obj;
        if (peek() == '}') { ++pos_; return Json(std::move(obj)); }
        while (true) {
            if (peek() != '"') error("expected string key");
            std::string key = parseString();
            if (peek() != ':') error("expected ':'");
            ++pos_;
            obj[std::move(key)] = parseValue(depth + 1);
            const char c = peek();
            ++pos_;
            if (c == '}') break;
            if (c != ',') error("expected ',' or '}'");
        }
        return Json(std::move(obj));
    }

    Json parseArray(size_t depth) {
        ++pos_;  // [
        Json::Array arr;
        if (peek() == ']') { ++pos_; return Json(std::move(arr)); }
        while (true) {
            arr.push_back(parseValue(depth + 1));
            const char c = peek();
            ++pos_;
            if (c == ']') break;
            if (c != ',') error("expected ',' or ']'");
        }
        return Json(std::move(arr));
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    uint32_t parseHex4() {
        if (pos_ + 4 > s_.size()) error("bad \\u escape");
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char h = s_[pos_++];
            v <<= 4;
            if (h >= '0' && h <= '9') v |= static_cast<uint32_t>(h - '0');
            else if (h >= 'a' && h <= 'f') v |= static_cast<uint32_t>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') v |= static_cast<uint32_t>(h - 'A' + 10);
            else error("bad \\u escape");
        }
        return v;
    }

    std::string parseString() {
        ++pos_;  // "
        std::string out;
        while (true) {
            if (pos_ >= s_.size()) error("unterminated string");
            const char c = s_[pos_++];
            if (c == '"') break;
            if (static_cast<unsigned char>(c) < 0x20) error("control character in string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= s_.size()) error("bad escape");
            const char e = s_[pos_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t cp = parseHex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF) {  // surrogate pair
                        if (pos_ + 2 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            const uint32_t lo = parseHex4();
                            if (lo < 0xDC00 || lo > 0xDFFF) error("bad surrogate pair");
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else {
                            error("lone surrogate");
                        }
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: error("bad escape");
            }
        }
        return out;
    }

    Json parseNumber() {
        const size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        auto digits = [&] {
            const size_t b = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            return pos_ > b;
        };
        if (!digits()) error("bad number");
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (!digits()) error("bad number");
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (!digits()) error("bad number");
        }
        return Json(std::strtod(s_.c_str() + start, nullptr));
    }

    const std::string& s_;
    size_t pos_ = 0;
    size_t maxDepth_;
};

}  // namespace

Json Json::parse(const std::string& text, size_t maxDepth) { return Parser(text, maxDepth).parseDocument(); }

bool Json::asBool() const {
    if (!isBool()) throw JsonError("not a boolean");
    return std::get<bool>(v_);
}
double Json::asNumber() const {
    if (!isNumber()) throw JsonError("not a number");
    return std::get<double>(v_);
}
int64_t Json::asInt() const {
    const double d = asNumber();
    if (d != std::floor(d) || std::fabs(d) > 9007199254740992.0) throw JsonError("not an integer");
    return static_cast<int64_t>(d);
}
const std::string& Json::asString() const {
    if (!isString()) throw JsonError("not a string");
    return std::get<std::string>(v_);
}
const Json::Array& Json::asArray() const {
    if (!isArray()) throw JsonError("not an array");
    return *std::get<std::shared_ptr<Array>>(v_);
}
const Json::Object& Json::asObject() const {
    if (!isObject()) throw JsonError("not an object");
    return *std::get<std::shared_ptr<Object>>(v_);
}

bool Json::has(const std::string& key) const { return isObject() && asObject().count(key) > 0; }

const Json& Json::operator[](const std::string& key) const {
    static const Json null;
    if (!isObject()) return null;
    const auto& o = asObject();
    auto it = o.find(key);
    return it == o.end() ? null : it->second;
}

std::string Json::getString(const std::string& key, const std::string& def) const {
    const Json& v = (*this)[key];
    return v.isString() ? v.asString() : def;
}

int64_t Json::getInt(const std::string& key, int64_t def) const {
    const Json& v = (*this)[key];
    return v.isNumber() ? v.asInt() : def;
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

std::string Json::dump(bool pretty) const {
    std::string out;
    dumpTo(out, pretty, 0);
    return out;
}

void Json::dumpTo(std::string& out, bool pretty, int indent) const {
    auto newline = [&](int ind) {
        if (!pretty) return;
        out += '\n';
        out.append(static_cast<size_t>(ind) * 2, ' ');
    };
    if (isNull()) {
        out += "null";
    } else if (isBool()) {
        out += asBool() ? "true" : "false";
    } else if (isNumber()) {
        const double d = asNumber();
        char buf[64];
        if (std::isfinite(d) && d == std::floor(d) && std::fabs(d) < 1e15) {
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(d));
        } else if (std::isfinite(d)) {
            std::snprintf(buf, sizeof(buf), "%.17g", d);
        } else {
            std::snprintf(buf, sizeof(buf), "null");
        }
        out += buf;
    } else if (isString()) {
        out += '"';
        out += jsonEscape(asString());
        out += '"';
    } else if (isArray()) {
        const auto& a = asArray();
        out += '[';
        for (size_t i = 0; i < a.size(); ++i) {
            if (i) out += ',';
            newline(indent + 1);
            a[i].dumpTo(out, pretty, indent + 1);
        }
        if (!a.empty()) newline(indent);
        out += ']';
    } else {
        const auto& o = asObject();
        out += '{';
        bool first = true;
        for (const auto& [k, v] : o) {
            if (!first) out += ',';
            first = false;
            newline(indent + 1);
            out += '"';
            out += jsonEscape(k);
            out += pretty ? "\": " : "\":";
            v.dumpTo(out, pretty, indent + 1);
        }
        if (!o.empty()) newline(indent);
        out += '}';
    }
}

}  // namespace gavel
