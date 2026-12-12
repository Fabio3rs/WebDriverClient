// tests/id_serialization_test.cpp
import webdriverclient.bidi.core;
#include <gtest/gtest.h>

using namespace bidi::core;

TEST(IdSafety, MaxSafeId) {
    constexpr auto max = MAX_SAFE_ID;
    EXPECT_TRUE(is_id_safe(max));
    EXPECT_FALSE(is_id_safe(max + 1ULL));
}

TEST(ParseResponse, SafeId) {
    const auto id = MAX_SAFE_ID;
    // Use core build_command to serialize
    const auto payload = build_command(id, "dummy.method", {});

    // Inspect raw JSON
    auto parsed_val = boost::json::parse(payload);
    ASSERT_TRUE(parsed_val.is_object());
    auto &obj = parsed_val.as_object();
    // id should be numeric when safe
    ASSERT_TRUE(obj["id"].is_int64());

    // Now craft a response payload to parse_response
    boost::json::object resp;
    resp["id"] = static_cast<std::int64_t>(id);
    resp["type"] = "success";
    resp["result"] = boost::json::object{};
    const auto resp_payload = boost::json::serialize(resp);
    auto parsed = parse_response(resp_payload);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->id, id);
    EXPECT_TRUE(is_id_safe(parsed->id));
}

TEST(ParseResponse, RejectsIdsOutsideJsUint) {
    EXPECT_THROW((void)build_command(MAX_SAFE_ID + 1, "dummy.method", {}),
                 std::out_of_range);
    EXPECT_FALSE(parse_response(
        R"({"id":9007199254740992,"type":"success","result":{}})"));
    EXPECT_FALSE(parse_response(R"({"id":"1","type":"success","result":{}})"));
    EXPECT_FALSE(parse_response(R"({"id":1.0,"type":"success","result":{}})"));
}

TEST(ParseResponse, DistinguishesZeroFromNullErrorId) {
    auto error = parse_response(
        R"({"id":null,"type":"error","error":"invalid argument","message":"bad"})");
    ASSERT_TRUE(error);
    EXPECT_FALSE(error->has_id);
    EXPECT_EQ(error->error_code_raw, "invalid argument");

    const auto zero =
        parse_response(R"({"id":0,"type":"success","result":{}})");
    ASSERT_TRUE(zero);
    EXPECT_TRUE(zero->has_id);
    EXPECT_EQ(zero->id, 0U);
    EXPECT_FALSE(parse_response(R"({"id":null,"type":"success","result":{}})"));
}
