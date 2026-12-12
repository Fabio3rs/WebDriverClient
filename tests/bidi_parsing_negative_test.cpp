import webdriverclient.bidi.core;
#include <gtest/gtest.h>

using namespace bidi::core;

TEST(BidiParsingNegative, DetectMessageKindVariants) {
    // Response success
    EXPECT_EQ(detect_message_kind("{\"id\":1,\"type\":\"success\"}"),
              MessageKind::Response);
    // Response error
    EXPECT_EQ(detect_message_kind("{\"id\":2, \"type\": \"error\"}"),
              MessageKind::Response);
    // Event
    EXPECT_EQ(detect_message_kind("{\"type\":\"event\",\"method\":\"x\"}"),
              MessageKind::Event);
    // Command
    EXPECT_EQ(detect_message_kind("{\"id\":3,\"method\":\"x\"}"),
              MessageKind::Command);
    // Unknown (missing id for command semantics)
    EXPECT_EQ(detect_message_kind("{\"method\":\"x\"}"), MessageKind::Unknown);
    // Unknown (no markers)
    EXPECT_EQ(detect_message_kind("{}"), MessageKind::Unknown);
}

TEST(BidiParsingNegative, ParseResponseInvalidCases) {
    // Missing id
    EXPECT_FALSE(parse_response("{\"type\":\"success\",\"result\":{}}"));
    // Missing type
    EXPECT_FALSE(parse_response("{\"id\":1,\"result\":{}}"));
    // Unknown type
    EXPECT_FALSE(parse_response("{\"id\":1,\"type\":\"weird\"}"));
    // Missing required error fields preserve the numeric correlation ID.
    auto err = parse_response(R"({"id":2,"type":"error"})");
    ASSERT_TRUE(err.has_value());
    EXPECT_FALSE(err->is_success);
    EXPECT_EQ(err->error_code_raw, "protocol_error");
    EXPECT_EQ(err->id, 2U);
    // A missing result cannot complete a command successfully.
    auto ok = parse_response(R"({"id":3,"type":"success"})");
    ASSERT_TRUE(ok.has_value());
    EXPECT_FALSE(ok->is_success);
    EXPECT_EQ(ok->error_code_raw, "protocol_error");
}

TEST(BidiParsingNegative, ParseEventInvalidCases) {
    // Missing type
    EXPECT_FALSE(parse_event("{\"method\":\"x\"}"));
    // Wrong type
    EXPECT_FALSE(parse_event("{\"type\":\"success\",\"method\":\"x\"}"));
    // Missing method
    EXPECT_FALSE(parse_event("{\"type\":\"event\"}"));
    EXPECT_FALSE(parse_event(R"({"type":"event","method":"x"})"));
    EXPECT_FALSE(parse_event(R"({"type":"event","method":"x","params":[]})"));
}
