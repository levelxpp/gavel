#include "gavel/json.h"
#include "test_framework.h"

using namespace gavel;

TEST(json_parses_and_dumps_roundtrip) {
    const Json j = Json::parse(R"({"a": 1, "b": [true, false, null, -2.5e3], "c": {"d": "x\ny"}})");
    CHECK_EQ(j.getInt("a"), 1);
    CHECK(j["b"].asArray()[0].asBool());
    CHECK(j["b"].asArray()[2].isNull());
    CHECK_EQ(j["b"].asArray()[3].asNumber(), -2500.0);
    CHECK_EQ(j["c"].getString("d"), std::string("x\ny"));
    CHECK_EQ(Json::parse(j.dump()).dump(), j.dump());
}

TEST(json_handles_escapes_and_unicode) {
    const Json j = Json::parse(R"(["quote\" slash\\ tab\t", "\u00e9\u4e2d", "\ud83d\ude00"])");
    CHECK_EQ(j.asArray()[0].asString(), std::string("quote\" slash\\ tab\t"));
    CHECK_EQ(j.asArray()[1].asString(), std::string("\xc3\xa9\xe4\xb8\xad"));
    CHECK_EQ(j.asArray()[2].asString(), std::string("\xf0\x9f\x98\x80"));
    CHECK_EQ(Json(std::string("a\"b\n\x01")).dump(), std::string("\"a\\\"b\\n\\u0001\""));
}

TEST(json_rejects_bad_input) {
    for (const char* bad : {"", "{", "[1,]", "{\"a\" 1}", "01x", "\"unterminated", "{\"a\":1} extra", "tru",
                            "\"ctrl\x01\"", "[\"\\ud800\"]", "-", "1.", "1e"}) {
        CHECK_THROWS(Json::parse(bad), JsonError);
    }
    std::string deep(200, '[');
    CHECK_THROWS(Json::parse(deep + std::string(200, ']')), JsonError);  // depth limit
}

TEST(json_integers_and_types) {
    CHECK_EQ(Json(int64_t{1234567890123}).dump(), std::string("1234567890123"));
    CHECK_THROWS(Json(1.5).asInt(), JsonError);
    CHECK_THROWS(Json("x").asNumber(), JsonError);
    CHECK(Json::parse("{}")["missing"].isNull());
    CHECK_EQ(Json::parse("{}").getString("missing", "def"), std::string("def"));
}
