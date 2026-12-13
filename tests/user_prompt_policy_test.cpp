import webdriverclient.bidi.user_prompt_handler;
import webdriverclient.deps.boost;
#include <gtest/gtest.h>

using namespace bidi;
using namespace bidi::types::browsing_context;
using namespace bidi::types::session;

namespace {

class PromptLifecycle : public testing::Test {
  protected:
    using Complete =
        std::function<void(bool, const boost::json::object &,
                           const std::string &, const std::string &)>;

    boost::asio::io_context io;
    std::shared_ptr<core::BiDiSession> session =
        std::make_shared<core::BiDiSession>(
            std::make_shared<core::WebSocketClient>(io));
    std::shared_ptr<Client> client = std::make_shared<Client>(session);
    std::vector<std::string> subscriptions;
    std::vector<std::string> removed;
    std::string rejected_event;
    bool hold_opened = false;
    Complete confirm_opened;

    PromptLifecycle() {
        session->set_transport_sender([this](const std::string &method,
                                             const boost::json::object &params,
                                             std::chrono::milliseconds,
                                             auto complete) {
            if (method == "session.subscribe") {
                for (const auto &event : params.at("events").as_array()) {
                    subscriptions.emplace_back(event.as_string());
                    if (subscriptions.back() == rejected_event) {
                        complete(false, {}, "invalid argument",
                                 "fixture rejected subscription");
                        return;
                    }
                }
                if (hold_opened && subscriptions.back() ==
                                       "browsingContext.userPromptOpened") {
                    confirm_opened = std::move(complete);
                    return;
                }
                complete(true, {{"subscription", subscriptions.back()}}, "",
                         "");
            } else {
                EXPECT_EQ(method, "session.unsubscribe");
                for (const auto &id : params.at("subscriptions").as_array()) {
                    removed.emplace_back(id.as_string());
                }
                complete(true, {}, "", "");
            }
        });
    }

    void run() {
        io.restart();
        io.run();
    }

    void emit_opened() {
        session->test_inject_message(
            R"({"type":"event","method":"browsingContext.userPromptOpened","params":{"context":"ctx","handler":"ignore","message":"Hi","type":"alert"}})");
    }
};

TEST_F(PromptLifecycle, CreationStartsOnlyWhenMaterialized) {
    auto future = [&] {
        auto task = bidi::UserPromptHandler::create(client);
        run();
        EXPECT_TRUE(subscriptions.empty());
        return task.as_boost_future();
    }();

    run();
    auto handler = future.get();
    EXPECT_TRUE(handler->is_active());
    EXPECT_EQ(subscriptions.size(), 2U);
    handler.reset();
    run();
    EXPECT_EQ(removed.size(), 2U);
}

TEST_F(PromptLifecycle, CancellationBeforeStartDoesNotSubscribe) {
    auto task = bidi::UserPromptHandler::create(client);
    task.request_stop();
    auto future = task.as_boost_future();
    run();
    EXPECT_THROW(future.get(), std::exception);
    EXPECT_TRUE(subscriptions.empty());
}

TEST_F(PromptLifecycle, FailedOpenedSubscriptionReleasesClosedSubscription) {
    rejected_event = "browsingContext.userPromptOpened";
    auto future = bidi::UserPromptHandler::create(client).as_boost_future();
    run();
    EXPECT_THROW(future.get(), std::exception);
    EXPECT_EQ(removed,
              std::vector<std::string>{"browsingContext.userPromptClosed"});
}

TEST_F(PromptLifecycle, CancellationRollsBackLateSubscriptionConfirmation) {
    hold_opened = true;
    auto task = bidi::UserPromptHandler::create(client);
    auto future = task.as_boost_future();
    io.poll();
    ASSERT_TRUE(confirm_opened);

    task.request_stop();
    io.poll();
    EXPECT_EQ(removed,
              std::vector<std::string>{"browsingContext.userPromptClosed"});
    confirm_opened(true, {{"subscription", "opened-id"}}, "", "");
    run();
    EXPECT_THROW(future.get(), std::exception);
    EXPECT_EQ(removed, (std::vector<std::string>{
                           "browsingContext.userPromptClosed", "opened-id"}));
}

TEST_F(PromptLifecycle, QueuedEventDoesNotKeepHandlerAlive) {
    int callbacks = 0;
    auto config = UserPromptHandlerConfig::custom(
        [&callbacks](const auto &) -> std::optional<UserPromptResolution> {
            ++callbacks;
            return std::nullopt;
        });
    auto future = bidi::UserPromptHandler::create(client, std::move(config))
                      .as_boost_future();
    run();
    auto handler = future.get();
    const auto weak = std::weak_ptr(handler);
    boost::asio::post(session->get_executor(), [&] {
        emit_opened();
        handler.reset();
        EXPECT_TRUE(weak.expired());
    });
    run();
    EXPECT_EQ(callbacks, 0);
}

TEST_F(PromptLifecycle, CustomCallbackCanReplaceItsOwnPolicy) {
    auto future = bidi::UserPromptHandler::create(
                      client, UserPromptHandlerConfig::ignore_all())
                      .as_boost_future();
    run();
    auto handler = future.get();
    auto calls = std::make_shared<int>(0);
    handler->set_policy(UserPromptHandlerConfig::custom(
        [calls,
         &handler](const auto &params) -> std::optional<UserPromptResolution> {
            handler->set_policy(UserPromptHandlerConfig::ignore_all());
            EXPECT_EQ(params.context, "ctx");
            ++*calls;
            return std::nullopt;
        }));

    boost::asio::post(session->get_executor(), [&] {
        emit_opened();
        emit_opened();
    });
    run();
    EXPECT_EQ(*calls, 1);
}

TEST_F(PromptLifecycle, MovingHandlerPreservesItsRegisteredCallback) {
    int callbacks = 0;
    auto config = UserPromptHandlerConfig::custom(
        [&callbacks](const auto &) -> std::optional<UserPromptResolution> {
            ++callbacks;
            return std::nullopt;
        });
    auto future = bidi::UserPromptHandler::create(client, std::move(config))
                      .as_boost_future();
    run();
    auto handler = future.get();
    bidi::UserPromptHandler moved(std::move(*handler));
    handler.reset();
    EXPECT_TRUE(moved.is_active());
    boost::asio::post(session->get_executor(), [&] { emit_opened(); });
    run();
    EXPECT_EQ(callbacks, 1);
}

} // namespace

// ======================== UserPromptHandlerConfig Tests
// ========================

TEST(UserPromptPolicy, ConfigFactoryAcceptAll) {
    auto config = UserPromptHandlerConfig::accept_all();
    EXPECT_EQ(config.policy, UserPromptPolicy::AcceptAll);
    EXPECT_FALSE(config.custom_handler.has_value());
}

TEST(UserPromptPolicy, ConfigFactoryDismissAll) {
    auto config = UserPromptHandlerConfig::dismiss_all();
    EXPECT_EQ(config.policy, UserPromptPolicy::DismissAll);
    EXPECT_FALSE(config.custom_handler.has_value());
}

TEST(UserPromptPolicy, ConfigFactoryIgnoreAll) {
    auto config = UserPromptHandlerConfig::ignore_all();
    EXPECT_EQ(config.policy, UserPromptPolicy::IgnoreAll);
    EXPECT_FALSE(config.custom_handler.has_value());
}

TEST(UserPromptPolicy, ConfigFactoryCustom) {
    bool callback_invoked = false;
    auto callback =
        [&callback_invoked](const UserPromptOpenedParameters & /*ununsed*/) {
            callback_invoked = true;
            return std::optional<UserPromptResolution>{
                UserPromptResolution{.accept = true, .user_text = "input"}};
        };

    auto config = UserPromptHandlerConfig::custom(callback);
    EXPECT_EQ(config.policy, UserPromptPolicy::Custom);
    ASSERT_TRUE(config.custom_handler.has_value());

    // Verify callback is stored and callable
    UserPromptOpenedParameters dummy_params;
    dummy_params.context = "test";
    dummy_params.handler = UserPromptAction::Accept;
    dummy_params.message = "test message";
    dummy_params.type = UserPromptType::Alert;

    auto result = (*config.custom_handler)(dummy_params);
    EXPECT_TRUE(callback_invoked);
    EXPECT_TRUE(result.has_value());
}

// ======================== JSON to UserPromptOpenedParameters Tests
// ========================

TEST(UserPromptPolicy, FromJsonPromptOpenedComplete) {
    boost::json::object obj;
    obj["context"] = "CTX-123";
    obj["handler"] = "accept";
    obj["message"] = "Are you sure?";
    obj["type"] = "confirm";
    obj["defaultValue"] = "default text";

    auto params = from_json_prompt_opened(obj);

    EXPECT_EQ(params.context, "CTX-123");
    EXPECT_EQ(params.handler, UserPromptAction::Accept);
    EXPECT_EQ(params.message, "Are you sure?");
    EXPECT_EQ(params.type, UserPromptType::Confirm);
    ASSERT_TRUE(params.default_value.has_value());
    EXPECT_EQ(*params.default_value, "default text");
}

TEST(UserPromptPolicy, FromJsonPromptOpenedMinimal) {
    boost::json::object obj;
    obj["context"] = "CTX-456";
    obj["handler"] = "dismiss";
    obj["message"] = "Alert!";
    obj["type"] = "alert";
    // No defaultValue (optional)

    auto params = from_json_prompt_opened(obj);

    EXPECT_EQ(params.context, "CTX-456");
    EXPECT_EQ(params.handler, UserPromptAction::Dismiss);
    EXPECT_EQ(params.message, "Alert!");
    EXPECT_EQ(params.type, UserPromptType::Alert);
    EXPECT_FALSE(params.default_value.has_value());
}

TEST(UserPromptPolicy, FromJsonPromptOpenedAllTypes) {
    // Test all UserPromptType values
    const std::vector<std::pair<const char *, UserPromptType>> type_pairs = {
        {"alert", UserPromptType::Alert},
        {"beforeUnload", UserPromptType::BeforeUnload},
        {"confirm", UserPromptType::Confirm},
        {"prompt", UserPromptType::Prompt}};

    for (const auto &[type_str, expected_type] : type_pairs) {
        boost::json::object obj;
        obj["context"] = "CTX";
        obj["handler"] = "ignore";
        obj["message"] = "message";
        obj["type"] = type_str;

        auto params = from_json_prompt_opened(obj);
        EXPECT_EQ(params.type, expected_type);
    }
}

TEST(UserPromptPolicy, FromJsonPromptOpenedMissingContext) {
    boost::json::object obj;
    // Missing "context"
    obj["handler"] = "accept";
    obj["message"] = "message";
    obj["type"] = "alert";

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_opened(obj); },
        std::runtime_error);
}

TEST(UserPromptPolicy, FromJsonPromptOpenedMissingHandler) {
    boost::json::object obj;
    obj["context"] = "CTX";
    // Missing "handler"
    obj["message"] = "message";
    obj["type"] = "alert";

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_opened(obj); },
        std::runtime_error);
}

TEST(UserPromptPolicy, FromJsonPromptOpenedMissingMessage) {
    boost::json::object obj;
    obj["context"] = "CTX";
    obj["handler"] = "accept";
    // Missing "message"
    obj["type"] = "alert";

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_opened(obj); },
        std::runtime_error);
}

TEST(UserPromptPolicy, FromJsonPromptOpenedMissingType) {
    boost::json::object obj;
    obj["context"] = "CTX";
    obj["handler"] = "accept";
    obj["message"] = "message";
    // Missing "type"

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_opened(obj); },
        std::runtime_error);
}

TEST(UserPromptPolicy, FromJsonPromptOpenedInvalidType) {
    boost::json::object obj;
    obj["context"] = "CTX";
    obj["handler"] = "accept";
    obj["message"] = "message";
    obj["type"] = "invalid_type";

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_opened(obj); },
        std::runtime_error);
}

// ======================== JSON to UserPromptClosedParameters Tests
// ========================

TEST(UserPromptPolicy, FromJsonPromptClosedComplete) {
    boost::json::object obj;
    obj["context"] = "CTX-789";
    obj["accepted"] = true;
    obj["type"] = "prompt";
    obj["userText"] = "user input";

    auto params = from_json_prompt_closed(obj);

    EXPECT_EQ(params.context, "CTX-789");
    EXPECT_TRUE(params.accepted);
    EXPECT_EQ(params.type, UserPromptType::Prompt);
    ASSERT_TRUE(params.user_text.has_value());
    EXPECT_EQ(*params.user_text, "user input");
}

TEST(UserPromptPolicy, FromJsonPromptClosedMinimal) {
    boost::json::object obj;
    obj["context"] = "CTX-000";
    obj["accepted"] = false;
    obj["type"] = "confirm";
    // No userText (optional)

    auto params = from_json_prompt_closed(obj);

    EXPECT_EQ(params.context, "CTX-000");
    EXPECT_FALSE(params.accepted);
    EXPECT_EQ(params.type, UserPromptType::Confirm);
    EXPECT_FALSE(params.user_text.has_value());
}

TEST(UserPromptPolicy, FromJsonPromptClosedMissingContext) {
    boost::json::object obj;
    // Missing "context"
    obj["accepted"] = true;
    obj["type"] = "alert";

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_closed(obj); },
        std::runtime_error);
}

TEST(UserPromptPolicy, FromJsonPromptClosedMissingAccepted) {
    boost::json::object obj;
    obj["context"] = "CTX";
    // Missing "accepted"
    obj["type"] = "alert";

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_closed(obj); },
        std::runtime_error);
}

TEST(UserPromptPolicy, FromJsonPromptClosedMissingType) {
    boost::json::object obj;
    obj["context"] = "CTX";
    obj["accepted"] = true;
    // Missing "type"

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_closed(obj); },
        std::runtime_error);
}

TEST(UserPromptPolicy, FromJsonPromptClosedInvalidType) {
    boost::json::object obj;
    obj["context"] = "CTX";
    obj["accepted"] = true;
    obj["type"] = "not_a_valid_type";

    EXPECT_THROW(
        { [[maybe_unused]] auto result = from_json_prompt_closed(obj); },
        std::runtime_error);
}

// ======================== UserPromptResolution Tests ========================

TEST(UserPromptPolicy, UserPromptResolutionDefaultConstruction) {
    UserPromptResolution resolution;
    EXPECT_TRUE(resolution.accept); // Default: true
    EXPECT_FALSE(resolution.user_text.has_value());
}

TEST(UserPromptPolicy, UserPromptResolutionDesignatedInitializers) {
    UserPromptResolution resolution{.accept = false,
                                    .user_text = "custom text"};
    EXPECT_FALSE(resolution.accept);
    ASSERT_TRUE(resolution.user_text.has_value());
    EXPECT_EQ(*resolution.user_text, "custom text");
}
