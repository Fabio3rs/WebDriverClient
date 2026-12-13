import webdriverclient.bidi.automation_session;
import webdriverclient.bidi.client;
import webdriverclient.bidi.network_intercept_handler;

#include <gtest/gtest.h>
#include <map>

namespace bidi {
namespace {

using namespace types::network;

struct InterceptFixture {
    using Complete =
        std::function<void(bool, const boost::json::object &,
                           const std::string &, const std::string &)>;
    struct Command {
        std::string method;
        boost::json::object params;
    };

    boost::asio::io_context ioc;
    std::shared_ptr<core::BiDiSession> session{
        std::make_shared<core::BiDiSession>(
            std::make_shared<core::WebSocketClient>(ioc))};
    std::shared_ptr<Client> client{std::make_shared<Client>(session)};
    std::vector<Command> commands;
    bool reject_subscription = false;
    bool reject_install = false;
    bool hold_install = false;
    bool hold_release = false;
    bool hold_removal = false;
    bool hold_resolution = false;
    bool intercept_already_removed = false;
    Complete complete_install;
    Complete complete_removal;
    Complete complete_resolution;
    std::map<std::string, Complete> complete_releases;

    InterceptFixture() {
        session->set_transport_sender([this](const std::string &method,
                                             const boost::json::object &params,
                                             std::chrono::milliseconds,
                                             auto complete) {
            commands.push_back({method, params});
            if (hold_install && method == "network.addIntercept") {
                complete_install = std::move(complete);
                return;
            }
            if (hold_resolution && method == "network.continueRequest") {
                complete_resolution = std::move(complete);
                return;
            }
            if (hold_release && method == "network.failRequest") {
                complete_releases.emplace(
                    std::string(params.at("request").as_string()),
                    std::move(complete));
                return;
            }
            if (hold_removal && method == "network.removeIntercept") {
                complete_removal = std::move(complete);
                return;
            }
            if (intercept_already_removed &&
                method == "network.removeIntercept") {
                complete(false, {}, "no such intercept", "already removed");
                return;
            }
            boost::json::object result;
            if (method == "network.addIntercept") {
                if (reject_install) {
                    complete(false, {}, "invalid argument",
                             "fixture intercept rejected");
                    return;
                }
                result["intercept"] = "owned-intercept";
            }
            if (method == "browsingContext.getTree") {
                result =
                    boost::json::parse(
                        R"({"contexts":[{"context":"owned-context","children":[{"context":"owned-child","children":null}]}]})")
                        .as_object();
            }
            if (method == "session.subscribe") {
                if (reject_subscription) {
                    complete(false, {}, "invalid argument",
                             "fixture subscription rejected");
                    return;
                }
                result["subscription"] =
                    "sub-" + std::to_string(commands.size());
            }
            complete(true, result, "", "");
        });
    }

    auto create(NetworkInterceptConfig config)
        -> std::shared_ptr<NetworkInterceptHandler> {
        auto future = NetworkInterceptHandler::create(client, std::move(config))
                          .as_boost_future();
        run();
        return future.get();
    }

    void run() {
        ioc.restart();
        ioc.run();
    }

    auto matching_request() const -> BaseParameters {
        return {.request = "request",
                .navigation = {},
                .context = "owned-context",
                .timestamp = 0,
                .redirect_count = 0,
                .is_blocked = true,
                .intercepts = std::vector<std::string>{"owned-intercept"}};
    }

    void emit_blocked_request(std::string_view request,
                              std::string_view intercept) {
        auto payload = boost::json::serialize(boost::json::object{
            {"type", "event"},
            {"method", "network.beforeRequestSent"},
            {"params",
             boost::json::object{
                 {"timestamp", 0},
                 {"redirectCount", 0},
                 {"isBlocked", true},
                 {"context", "owned-context"},
                 {"intercepts", boost::json::array{intercept}},
                 {"request",
                  boost::json::object{{"request", request},
                                      {"url", "http://127.0.0.1/"},
                                      {"method", "GET"},
                                      {"headers", boost::json::array{}}}}}}});
        boost::asio::post(session->get_executor(),
                          [session = session, payload = std::move(payload)] {
                              session->test_inject_message(payload);
                          });
    }
};

TEST(NetworkInterceptHandlerUnit,
     SessionCustomCallbacksFollowConfiguredPolicy) {
    for (auto policy :
         {NetworkInterceptPolicy::ContinueAll, NetworkInterceptPolicy::FailAll,
          NetworkInterceptPolicy::Custom}) {
        SCOPED_TRACE(static_cast<int>(policy));
        InterceptFixture fixture;
        int callbacks = 0;
        NetworkConfiguration config;
        config.enable_network_intercept = true;
        config.intercept_policy = policy;
        config.intercept_phases = {InterceptPhase::BeforeRequestSent,
                                   InterceptPhase::ResponseStarted,
                                   InterceptPhase::AuthRequired};
        config.before_request_handler = [&](const auto &) {
            ++callbacks;
            return RequestResolution{};
        };
        config.response_started_handler = [&](const auto &) {
            ++callbacks;
            return ResponseResolution{};
        };
        config.auth_required_handler = [&](const auto &) {
            ++callbacks;
            return AuthResolution{};
        };
        auto network = build_network_intercept_config(config, "owned-context");
        ASSERT_TRUE(network);
        auto handler = fixture.create(std::move(*network));
        fixture.commands.clear();

        handler->handle_before_request({fixture.matching_request(), {}});
        handler->handle_response_started({fixture.matching_request(), {}});
        handler->handle_auth_required({fixture.matching_request(), {}});
        fixture.run();

        EXPECT_EQ(callbacks, policy == NetworkInterceptPolicy::Custom ? 3 : 0);
        const bool fail = policy == NetworkInterceptPolicy::FailAll;
        ASSERT_EQ(fixture.commands.size(), 3U);
        EXPECT_EQ(fixture.commands[0].method,
                  fail ? "network.failRequest" : "network.continueRequest");
        EXPECT_EQ(fixture.commands[1].method,
                  fail ? "network.failRequest" : "network.continueResponse");
        EXPECT_EQ(fixture.commands[2].method, "network.continueWithAuth");
        EXPECT_EQ(fixture.commands[2].params.at("action"),
                  fail ? "cancel" : "default");
        auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
        fixture.run();
        EXPECT_NO_THROW(cleanup.get());
    }
}

TEST(NetworkInterceptHandlerUnit, SessionAuthDefaultsYieldToCustomPolicy) {
    for (auto policy : {NetworkInterceptPolicy::ContinueAll,
                        NetworkInterceptPolicy::Custom}) {
        SCOPED_TRACE(static_cast<int>(policy));
        InterceptFixture fixture;
        NetworkConfiguration config;
        config.enable_network_intercept = true;
        config.intercept_policy = policy;
        config.intercept_phases.clear();
        config.default_auth = AuthCredentials{.type = "password",
                                              .username = "default-user",
                                              .password = "fixture"};
        config.auth_required_handler = [](const auto &) {
            return AuthResolution{.action = InterceptAction::Continue,
                                  .auth_action = AuthAction::ProvideCredentials,
                                  .credentials =
                                      AuthCredentials{.type = "password",
                                                      .username = "custom-user",
                                                      .password = "fixture"}};
        };
        auto network = build_network_intercept_config(config, "owned-context");
        ASSERT_TRUE(network);
        auto handler = fixture.create(std::move(*network));
        ASSERT_FALSE(fixture.commands.empty());
        EXPECT_EQ(fixture.commands.back().method, "network.addIntercept");
        EXPECT_EQ(fixture.commands.back().params.at("phases"),
                  boost::json::array{"authRequired"});
        fixture.commands.clear();

        handler->handle_auth_required({fixture.matching_request(), {}});
        fixture.run();

        ASSERT_EQ(fixture.commands.size(), 1U);
        EXPECT_EQ(fixture.commands[0].method, "network.continueWithAuth");
        const auto &params = fixture.commands[0].params;
        EXPECT_EQ(params.at("action"), "provideCredentials");
        EXPECT_EQ(params.at("credentials").at("username"),
                  policy == NetworkInterceptPolicy::Custom ? "custom-user"
                                                           : "default-user");
        auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
        fixture.run();
        EXPECT_NO_THROW(cleanup.get());
    }
}

TEST(NetworkInterceptHandlerUnit,
     ResolvesEventReceivedBeforeInstallConfirmation) {
    InterceptFixture fixture;
    fixture.hold_install = true;
    auto task = NetworkInterceptHandler::create(
        fixture.client, NetworkInterceptConfig::continue_all());
    auto created = task.as_boost_future();
    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_install);
    ASSERT_EQ(fixture.commands.size(), 2U);
    EXPECT_EQ(fixture.commands.front().method, "session.subscribe");
    EXPECT_EQ(fixture.commands.back().method, "network.addIntercept");

    fixture.emit_blocked_request("early", "owned-intercept");
    fixture.emit_blocked_request("foreign", "another-intercept");
    fixture.ioc.poll();
    EXPECT_EQ(fixture.commands.size(), 2U);
    fixture.complete_install(true, {{"intercept", "owned-intercept"}}, "", "");
    fixture.run();

    auto handler = created.get();
    ASSERT_TRUE(handler);
    ASSERT_EQ(fixture.commands.size(), 3U);
    EXPECT_EQ(fixture.commands.back().method, "network.continueRequest");
    EXPECT_EQ(fixture.commands.back().params.at("request"), "early");
    auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
    fixture.run();
    EXPECT_NO_THROW(cleanup.get());
}

TEST(NetworkInterceptHandlerUnit, BufferedRequestKeepsItsOriginalDeadline) {
    using namespace std::chrono_literals;
    InterceptFixture fixture;
    fixture.hold_install = true;
    auto task = NetworkInterceptHandler::create(
        fixture.client, NetworkInterceptConfig::continue_all());
    auto created = task.as_boost_future();
    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_install);

    fixture.emit_blocked_request("expired", "owned-intercept");
    fixture.ioc.poll();
    fixture.ioc.run_for(2050ms);
    ASSERT_EQ(fixture.commands.size(), 2U);
    fixture.complete_install(true, {{"intercept", "owned-intercept"}}, "", "");
    fixture.run();

    auto handler = created.get();
    ASSERT_TRUE(handler);
    ASSERT_EQ(fixture.commands.size(), 3U);
    EXPECT_EQ(fixture.commands.back().method, "network.failRequest");
    EXPECT_EQ(fixture.commands.back().params.at("request"), "expired");
    auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
    fixture.run();
    EXPECT_THROW(cleanup.get(), boost::system::system_error);
}

TEST(NetworkInterceptHandlerUnit, DispatchDelayCountsAgainstRequestDeadline) {
    using namespace std::chrono_literals;
    InterceptFixture fixture;
    bool policy_called = false;
    auto handler = fixture.create(
        NetworkInterceptConfig::custom({InterceptPhase::BeforeRequestSent},
                                       [&](const BeforeRequestSentParameters &)
                                           -> std::optional<RequestResolution> {
                                           policy_called = true;
                                           return RequestResolution{};
                                       }));
    fixture.commands.clear();
    handler->handle_before_request({fixture.matching_request(), {}});

    // Leave the event queued on its strand until the deadline expires.
    boost::asio::io_context clock;
    boost::asio::steady_timer elapsed(clock, 2050ms);
    elapsed.async_wait([](boost::system::error_code ec) { EXPECT_FALSE(ec); });
    clock.run();
    fixture.run();

    EXPECT_FALSE(policy_called);
    ASSERT_EQ(fixture.commands.size(), 1U);
    EXPECT_EQ(fixture.commands.front().method, "network.failRequest");
    auto cleanup = boost::asio::co_spawn(fixture.ioc, handler->cleanup()(),
                                         boost::asio::use_future_t<>{});
    fixture.run();
    try {
        cleanup.get();
        ADD_FAILURE() << "Expected the intercept deadline to expire";
    } catch (const boost::system::system_error &error) {
        EXPECT_EQ(error.code(), boost::asio::error::timed_out);
    }
}

TEST(NetworkInterceptHandlerUnit, ResolutionCommandKeepsTheEventDeadline) {
    using namespace std::chrono_literals;
    InterceptFixture fixture;
    bool policy_called = false;
    auto handler = fixture.create(
        NetworkInterceptConfig::custom({InterceptPhase::BeforeRequestSent},
                                       [&](const BeforeRequestSentParameters &)
                                           -> std::optional<RequestResolution> {
                                           policy_called = true;
                                           fixture.ioc.stop();
                                           return RequestResolution{};
                                       }));
    fixture.commands.clear();
    handler->handle_before_request({fixture.matching_request(), {}});
    fixture.run();
    ASSERT_TRUE(policy_called);
    ASSERT_TRUE(fixture.commands.empty());

    boost::asio::io_context clock;
    boost::asio::steady_timer elapsed(clock, 2050ms);
    elapsed.async_wait([](boost::system::error_code ec) { EXPECT_FALSE(ec); });
    clock.run();
    fixture.run();

    ASSERT_EQ(fixture.commands.size(), 1U);
    EXPECT_EQ(fixture.commands.front().method, "network.failRequest");
    auto cleanup = boost::asio::co_spawn(fixture.ioc, handler->cleanup()(),
                                         boost::asio::use_future_t<>{});
    fixture.run();
    try {
        cleanup.get();
        ADD_FAILURE() << "Expected the intercept deadline to expire";
    } catch (const boost::system::system_error &error) {
        EXPECT_EQ(error.code(), boost::asio::error::timed_out);
    }
}

TEST(NetworkInterceptHandlerUnit,
     ResolutionDeadlineExpiresWhileWaitingForReply) {
    using namespace std::chrono_literals;
    InterceptFixture fixture;
    auto handler = fixture.create(NetworkInterceptConfig::continue_all());
    fixture.commands.clear();
    fixture.hold_resolution = true;
    handler->handle_before_request({fixture.matching_request(), {}});
    fixture.ioc.restart();
    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_resolution);

    fixture.ioc.run_for(3s);
    ASSERT_EQ(fixture.commands.size(), 2U);
    EXPECT_EQ(fixture.commands[0].method, "network.continueRequest");
    EXPECT_EQ(fixture.commands[1].method, "network.failRequest");

    fixture.complete_resolution(true, {}, "", "");
    auto cleanup = boost::asio::co_spawn(fixture.ioc, handler->cleanup()(),
                                         boost::asio::use_future_t<>{});
    fixture.run();
    try {
        cleanup.get();
        ADD_FAILURE() << "Expected the intercept deadline to expire";
    } catch (const boost::system::system_error &error) {
        EXPECT_EQ(error.code(), boost::asio::error::timed_out);
    }
}

TEST(NetworkInterceptHandlerUnit, CreateAndCleanupStartOnConsumption) {
    InterceptFixture fixture;
    auto creation = NetworkInterceptHandler::create(
        fixture.client, NetworkInterceptConfig::continue_all());
    fixture.ioc.poll();
    EXPECT_TRUE(fixture.commands.empty());

    auto created = creation.as_boost_future();
    fixture.run();
    auto handler = created.get();
    ASSERT_TRUE(handler);
    EXPECT_TRUE(handler->is_active());
    fixture.commands.clear();

    auto cleanup = handler->cleanup();
    fixture.ioc.restart();
    fixture.ioc.poll();
    EXPECT_TRUE(fixture.commands.empty());
    EXPECT_TRUE(handler->is_active());

    auto removed = cleanup(boost::asio::use_future_t<>{});
    fixture.run();
    EXPECT_NO_THROW(removed.get());
    EXPECT_FALSE(handler->is_active());
    ASSERT_FALSE(fixture.commands.empty());
    EXPECT_EQ(fixture.commands.front().method, "network.removeIntercept");
}

TEST(NetworkInterceptHandlerUnit, CancelledCreationDoesNotInstallIntercept) {
    InterceptFixture fixture;
    auto task = NetworkInterceptHandler::create(
        fixture.client, NetworkInterceptConfig::continue_all());
    task.request_stop();
    int completions = 0;
    task.finally([&](auto value, auto error, std::exception_ptr failure) {
        EXPECT_FALSE(value);
        EXPECT_FALSE(failure);
        EXPECT_EQ(error, boost::asio::error::operation_aborted);
        ++completions;
    });
    fixture.run();
    EXPECT_EQ(completions, 1);
    EXPECT_TRUE(fixture.commands.empty());
}

TEST(NetworkInterceptHandlerUnit, ReleasesOwnedRequestsWithMalformedEvents) {
    InterceptFixture fixture;
    auto handler = fixture.create(NetworkInterceptConfig::continue_all(
        {InterceptPhase::BeforeRequestSent, InterceptPhase::ResponseStarted,
         InterceptPhase::AuthRequired}));
    fixture.commands.clear();

    const auto emit = [&](std::string_view method, std::string_view request,
                          std::string_view intercept, bool blocked) {
        const auto message = boost::json::serialize(boost::json::object{
            {"type", "event"},
            {"method", method},
            {"params",
             boost::json::object{
                 {"timestamp", 0},
                 {"redirectCount", 0},
                 {"isBlocked", blocked},
                 {"context", "owned-context"},
                 {"intercepts", boost::json::array{intercept}},
                 {"request", boost::json::object{{"request", request}}},
                 {"response", boost::json::object{{"status", "invalid"}}}}}});
        boost::asio::post(fixture.session->get_executor(),
                          [session = fixture.session, message] {
                              session->test_inject_message(message);
                          });
    };
    emit("network.beforeRequestSent", "before", "owned-intercept", true);
    emit("network.responseStarted", "response", "owned-intercept", true);
    emit("network.authRequired", "auth", "owned-intercept", true);
    emit("network.authRequired", "foreign", "other-intercept", true);
    emit("network.responseStarted", "unblocked", "owned-intercept", false);
    fixture.run();

    EXPECT_EQ(fixture.commands.size(), 3U);
    const auto issued = [&](std::string_view request, std::string_view method) {
        return std::ranges::find_if(fixture.commands, [&](const auto &command) {
            const auto *id = command.params.if_contains("request");
            return command.method == method && id && id->is_string() &&
                   std::string_view(id->as_string()) == request;
        });
    };
    EXPECT_NE(issued("before", "network.failRequest"), fixture.commands.end());
    EXPECT_NE(issued("response", "network.failRequest"),
              fixture.commands.end());
    const auto cancel = issued("auth", "network.continueWithAuth");
    if (cancel != fixture.commands.end()) {
        EXPECT_EQ(cancel->params.at("action"), "cancel");
    } else {
        ADD_FAILURE()
            << "Expected the authentication challenge to be cancelled";
    }

    auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
    fixture.run();
    EXPECT_THROW(cleanup.get(), std::exception);
    EXPECT_FALSE(handler->is_active());
}

TEST(NetworkInterceptHandlerUnit,
     CancelledCreationRollsBackConfirmedIntercept) {
    InterceptFixture fixture;
    fixture.hold_install = true;
    auto task = NetworkInterceptHandler::create(
        fixture.client, NetworkInterceptConfig::continue_all());
    int completions = 0;
    task.finally([&](auto value, auto error, std::exception_ptr failure) {
        EXPECT_FALSE(value);
        EXPECT_FALSE(failure);
        EXPECT_EQ(error, boost::asio::error::operation_aborted);
        ++completions;
    });

    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_install);
    EXPECT_EQ(completions, 0);
    fixture.emit_blocked_request("cancelled-request", "cancelled-intercept");
    fixture.ioc.poll();
    task.request_stop();
    fixture.complete_install(true, {{"intercept", "cancelled-intercept"}}, "",
                             "");
    fixture.run();

    EXPECT_EQ(completions, 1);
    ASSERT_EQ(fixture.commands.size(), 5U);
    EXPECT_EQ(fixture.commands[0].method, "session.subscribe");
    EXPECT_EQ(fixture.commands[1].method, "network.addIntercept");
    EXPECT_EQ(fixture.commands[2].method, "network.failRequest");
    EXPECT_EQ(fixture.commands[2].params.at("request"), "cancelled-request");
    EXPECT_EQ(fixture.commands[3].method, "network.removeIntercept");
    EXPECT_EQ(fixture.commands[3].params.at("intercept"),
              "cancelled-intercept");
    EXPECT_EQ(fixture.commands[4].method, "session.unsubscribe");
}

TEST(NetworkInterceptHandlerUnit,
     ReentrantConfigUpdateKeepsCurrentPolicyAlive) {
    InterceptFixture fixture;
    std::weak_ptr<NetworkInterceptHandler> weak;
    const std::string marker(128, 'a');
    auto config = NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent},
        [&weak, marker](const BeforeRequestSentParameters &params)
            -> std::optional<RequestResolution> {
            if (auto current = weak.lock()) {
                auto replacement = NetworkInterceptConfig::fail_all(
                    {InterceptPhase::AuthRequired});
                replacement.contexts =
                    std::vector<std::string>{"other-context"};
                current->set_config(std::move(replacement));

                auto next = params;
                next.base.request = "next";
                current->handle_before_request(next);
            }
            RequestResolution resolution;
            resolution.headers =
                std::vector<Header>{{"X-Policy", StringBytes{marker}}};
            return resolution;
        });
    config.contexts = std::vector<std::string>{"owned-context"};
    auto handler = fixture.create(std::move(config));
    weak = handler;
    fixture.commands.clear();

    handler->handle_before_request({fixture.matching_request(), {}});
    auto outside = fixture.matching_request();
    outside.request = "outside";
    outside.context = "other-context";
    handler->handle_before_request({outside, {}});
    fixture.run();

    ASSERT_EQ(fixture.commands.size(), 2U);
    EXPECT_EQ(fixture.commands[0].method, "network.failRequest");
    EXPECT_EQ(fixture.commands[0].params.at("request"), "next");
    EXPECT_EQ(fixture.commands[1].method, "network.continueRequest");
    EXPECT_EQ(fixture.commands[1].params.at("request"), "request");
    const auto headers = boost::json::value_to<std::vector<Header>>(
        fixture.commands[1].params.at("headers"));
    EXPECT_EQ(headers,
              (std::vector<Header>{{"X-Policy", StringBytes{marker}}}));

    auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
    fixture.run();
    EXPECT_NO_THROW(cleanup.get());
}

TEST(NetworkInterceptHandlerUnit, CleanupStartedByPolicySkipsItsResolution) {
    InterceptFixture fixture;
    std::weak_ptr<NetworkInterceptHandler> weak;
    int cleanups = 0;
    auto handler = fixture.create(NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent},
        [&](const BeforeRequestSentParameters &)
            -> std::optional<RequestResolution> {
            if (auto current = weak.lock()) {
                current->cleanup().finally(
                    [&](auto error, std::exception_ptr failure) {
                        EXPECT_FALSE(error);
                        EXPECT_FALSE(failure);
                        ++cleanups;
                    });
            }
            return RequestResolution{};
        }));
    weak = handler;
    fixture.commands.clear();

    handler->handle_before_request({fixture.matching_request(), {}});
    EXPECT_NO_THROW(fixture.run());
    EXPECT_EQ(cleanups, 1);
    EXPECT_FALSE(handler->is_active());
    ASSERT_GE(fixture.commands.size(), 2U);
    EXPECT_EQ(fixture.commands[0].method, "network.failRequest");
    EXPECT_EQ(fixture.commands[1].method, "network.removeIntercept");
    EXPECT_TRUE(std::ranges::none_of(fixture.commands, [](const auto &command) {
        return command.method == "network.continueRequest";
    }));
}

struct PolicyFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

TEST(NetworkInterceptHandlerUnit, ThrowingPoliciesReleaseRequestsInEachPhase) {
    InterceptFixture fixture;
    auto handler = fixture.create(NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent, InterceptPhase::ResponseStarted,
         InterceptPhase::AuthRequired},
        [](const BeforeRequestSentParameters &)
            -> std::optional<RequestResolution> {
            throw PolicyFailure("request policy failed");
        },
        [](const ResponseStartedParameters &)
            -> std::optional<ResponseResolution> {
            throw PolicyFailure("response policy failed");
        },
        [](const AuthRequiredParameters &) -> std::optional<AuthResolution> {
            throw 42;
        }));
    fixture.commands.clear();

    auto request = fixture.matching_request();
    request.request = "before-request";
    handler->handle_before_request({request, {}});
    request.request = "response-started";
    handler->handle_response_started({request, {}});
    request.request = "auth-required";
    handler->handle_auth_required({request, {}});
    EXPECT_NO_THROW(fixture.run());

    ASSERT_EQ(fixture.commands.size(), 3U);
    EXPECT_EQ(fixture.commands[0].method, "network.failRequest");
    EXPECT_EQ(fixture.commands[0].params.at("request"), "before-request");
    EXPECT_EQ(fixture.commands[1].method, "network.failRequest");
    EXPECT_EQ(fixture.commands[1].params.at("request"), "response-started");
    EXPECT_EQ(fixture.commands[2].method, "network.continueWithAuth");
    EXPECT_EQ(fixture.commands[2].params.at("request"), "auth-required");
    EXPECT_EQ(fixture.commands[2].params.at("action"), "cancel");

    auto cleanup = boost::asio::co_spawn(fixture.ioc, handler->cleanup()(),
                                         boost::asio::use_future_t<>{});
    fixture.run();
    try {
        cleanup.get();
        ADD_FAILURE() << "Expected the policy failure to reach cleanup";
    } catch (const PolicyFailure &error) {
        EXPECT_STREQ(error.what(), "request policy failed");
    }
    EXPECT_FALSE(handler->is_active());
}

TEST(NetworkInterceptHandlerUnit, PolicyFailureReachesCleanupStartedByPolicy) {
    InterceptFixture fixture;
    std::weak_ptr<NetworkInterceptHandler> weak;
    std::exception_ptr delivered;
    auto handler = fixture.create(NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent},
        [&](const BeforeRequestSentParameters &)
            -> std::optional<RequestResolution> {
            if (auto current = weak.lock()) {
                current->cleanup().finally(
                    [&](auto error, std::exception_ptr failure) {
                        EXPECT_FALSE(error);
                        delivered = failure;
                    });
            }
            throw PolicyFailure("policy failed after starting cleanup");
        }));
    weak = handler;
    fixture.commands.clear();
    handler->handle_before_request({fixture.matching_request(), {}});
    EXPECT_NO_THROW(fixture.run());

    ASSERT_TRUE(delivered);
    EXPECT_THROW(std::rethrow_exception(delivered), PolicyFailure);
    EXPECT_FALSE(handler->is_active());
    EXPECT_EQ(std::ranges::count(fixture.commands, "network.failRequest",
                                 &InterceptFixture::Command::method),
              1);
}

TEST(NetworkInterceptHandlerUnit, CleanupWaitsForBlockedRequestRelease) {
    InterceptFixture fixture;
    auto handler = fixture.create(NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent},
        [](const BeforeRequestSentParameters &)
            -> std::optional<RequestResolution> {
            RequestResolution resolution;
            resolution.action = InterceptAction::Ignore;
            return resolution;
        }));
    fixture.hold_release = true;
    handler->handle_before_request({fixture.matching_request(), {}});
    auto operation = handler->cleanup();
    auto cleanup = operation(boost::asio::use_future_t<>{});
    handler.reset();
    fixture.ioc.restart();
    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_releases.contains("request"));
    EXPECT_EQ(std::ranges::count(fixture.commands, "network.removeIntercept",
                                 &InterceptFixture::Command::method),
              0);
    EXPECT_EQ(cleanup.wait_for(std::chrono::seconds(0)),
              std::future_status::timeout);

    fixture.complete_releases.at("request")(false, {}, "unknown error",
                                            "release rejected");
    fixture.ioc.run();
    try {
        cleanup.get();
        ADD_FAILURE() << "Expected the browser to reject the release";
    } catch (const std::runtime_error &error) {
        EXPECT_STREQ(
            error.what(),
            "network.failRequest failed: unknown error - release rejected");
    }
    EXPECT_EQ(std::ranges::count(fixture.commands, "network.removeIntercept",
                                 &InterceptFixture::Command::method),
              1);
}

TEST(NetworkInterceptHandlerUnit, CleanupReleasesRequestsArrivingDuringDrain) {
    InterceptFixture fixture;
    auto handler = fixture.create(NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent},
        [](const BeforeRequestSentParameters &)
            -> std::optional<RequestResolution> { return std::nullopt; }));
    fixture.hold_release = true;
    fixture.hold_removal = true;
    handler->handle_before_request({fixture.matching_request(), {}});
    auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
    fixture.ioc.restart();
    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_releases.contains("request"));
    EXPECT_FALSE(fixture.complete_removal);

    fixture.emit_blocked_request("late", "owned-intercept");
    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_releases.contains("late"));
    EXPECT_FALSE(fixture.complete_removal);

    fixture.complete_releases.at("request")(true, {}, "", "");
    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_removal);
    fixture.complete_removal(true, {}, "", "");
    fixture.ioc.poll();
    EXPECT_EQ(cleanup.wait_for(std::chrono::seconds(0)),
              std::future_status::timeout);

    fixture.complete_releases.at("late")(true, {}, "", "");
    fixture.ioc.run();
    EXPECT_NO_THROW(cleanup.get());
    EXPECT_FALSE(handler->is_active());
}

TEST(NetworkInterceptHandlerUnit, CleanupAcceptsResourcesAlreadyGone) {
    InterceptFixture fixture;
    auto handler = fixture.create(NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent},
        [](const BeforeRequestSentParameters &)
            -> std::optional<RequestResolution> { return std::nullopt; }));
    fixture.commands.clear();
    fixture.hold_release = true;
    fixture.intercept_already_removed = true;
    handler->handle_before_request({fixture.matching_request(), {}});
    auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
    fixture.ioc.restart();
    fixture.ioc.poll();
    ASSERT_TRUE(fixture.complete_releases.contains("request"));
    fixture.complete_releases.at("request")(false, {}, "no such request",
                                            "already resolved");
    fixture.run();
    EXPECT_NO_THROW(cleanup.get());
    EXPECT_FALSE(handler->is_active());

    auto again = handler->cleanup()(boost::asio::use_future_t<>{});
    fixture.run();
    EXPECT_NO_THROW(again.get());
    EXPECT_EQ(std::ranges::count(fixture.commands, "network.removeIntercept",
                                 &InterceptFixture::Command::method),
              1);
}

TEST(NetworkInterceptHandlerUnit,
     ResolvesOnlyMatchingBlockedRequestsAndPreservesHeaders) {
    InterceptFixture fixture;
    auto config = NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent},
        [](const BeforeRequestSentParameters &)
            -> std::optional<RequestResolution> {
            RequestResolution resolution;
            resolution.headers =
                std::vector<Header>{{"x-replace", StringBytes{"replacement"}}};
            return resolution;
        });
    config.contexts = std::vector<std::string>{"owned-context"};
    auto handler = fixture.create(std::move(config));
    fixture.commands.clear();

    BeforeRequestSentParameters event{
        .base = fixture.matching_request(),
        .request = {.request_id = "request",
                    .url = "http://127.0.0.1/",
                    .method = "GET",
                    .headers = {{"X-Replace", StringBytes{"old"}},
                                {"X-Keep", StringBytes{"keep"}}},
                    .body_size = {},
                    .initial_priority = {},
                    .referrer = {}}};
    auto unblocked = event;
    unblocked.base.is_blocked = false;
    auto another_intercept = event;
    another_intercept.base.intercepts =
        std::vector<std::string>{"other-intercept", "owned-intercept"};
    auto another_context = event;
    another_context.base.context = "other-context";
    event.base.context = "owned-child";

    handler->handle_before_request(unblocked);
    handler->handle_before_request(another_intercept);
    handler->handle_before_request(another_context);
    handler->handle_before_request(event);
    fixture.run();

    ASSERT_EQ(fixture.commands.size(), 1U);
    EXPECT_EQ(fixture.commands.front().method, "network.continueRequest");
    const auto headers = boost::json::value_to<std::vector<Header>>(
        fixture.commands.front().params.at("headers"));
    EXPECT_EQ(headers,
              (std::vector<Header>{{"X-Keep", StringBytes{"keep"}},
                                   {"x-replace", StringBytes{"replacement"}}}));

    auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
    handler.reset();
    fixture.run();
    EXPECT_NO_THROW(cleanup.get());
    ASSERT_GE(fixture.commands.size(), 2U);
    EXPECT_EQ(fixture.commands[1].method, "network.removeIntercept");
}

TEST(NetworkInterceptHandlerUnit,
     ProvidesResponseBeforeRequestAndCancelsAuthentication) {
    InterceptFixture fixture;
    auto config = NetworkInterceptConfig::custom(
        {InterceptPhase::BeforeRequestSent, InterceptPhase::AuthRequired},
        [](const BeforeRequestSentParameters &)
            -> std::optional<RequestResolution> {
            RequestResolution resolution;
            resolution.action = InterceptAction::Provide;
            resolution.body = StringBytes{"provided"};
            return resolution;
        },
        ResponseStartedCallback{},
        [](const AuthRequiredParameters &) -> std::optional<AuthResolution> {
            AuthResolution resolution;
            resolution.action = InterceptAction::Fail;
            return resolution;
        });
    auto handler = fixture.create(std::move(config));
    fixture.commands.clear();

    handler->handle_before_request({fixture.matching_request(), {}});
    handler->handle_auth_required({fixture.matching_request(), {}});
    auto invalid = fixture.client->continue_with_auth(
        "request",
        AuthAction::ProvideCredentials)(boost::asio::use_future_t<>{});
    fixture.run();

    ASSERT_EQ(fixture.commands.size(), 2U);
    EXPECT_EQ(fixture.commands[0].method, "network.provideResponse");
    EXPECT_EQ(fixture.commands[0].params.at("body").at("value"), "provided");
    EXPECT_EQ(fixture.commands[1].method, "network.continueWithAuth");
    EXPECT_EQ(fixture.commands[1].params.at("action"), "cancel");
    EXPECT_THROW(invalid.get(), std::invalid_argument);

    auto cleanup = handler->cleanup()(boost::asio::use_future_t<>{});
    fixture.run();
    EXPECT_NO_THROW(cleanup.get());
}

TEST(NetworkInterceptHandlerUnit, IgnoredRequestHasFallbackAndReportsDeadline) {
    InterceptFixture fixture;
    auto config =
        NetworkInterceptConfig::custom({InterceptPhase::BeforeRequestSent},
                                       [](const BeforeRequestSentParameters &)
                                           -> std::optional<RequestResolution> {
                                           RequestResolution resolution;
                                           resolution.action =
                                               InterceptAction::Ignore;
                                           return resolution;
                                       });
    auto handler = fixture.create(std::move(config));
    fixture.commands.clear();

    handler->handle_before_request({fixture.matching_request(), {}});
    handler->handle_before_request({fixture.matching_request(), {}});
    fixture.ioc.restart();
    fixture.ioc.run_for(std::chrono::seconds(3));

    ASSERT_EQ(fixture.commands.size(), 1U);
    EXPECT_EQ(fixture.commands.front().method, "network.failRequest");

    auto cleanup = boost::asio::co_spawn(fixture.ioc, handler->cleanup()(),
                                         boost::asio::use_future_t<>{});
    fixture.run();
    EXPECT_THROW(cleanup.get(), boost::system::system_error);
    EXPECT_FALSE(handler->is_active());
}

TEST(NetworkInterceptHandlerUnit,
     FailedSubscriptionPreventsInstallingIntercept) {
    InterceptFixture fixture;
    fixture.reject_subscription = true;
    auto operation = NetworkInterceptHandler::create(
        fixture.client, NetworkInterceptConfig::continue_all());
    auto result = boost::asio::co_spawn(fixture.ioc, operation(),
                                        boost::asio::use_future_t<>{});
    fixture.run();

    try {
        (void)result.get();
        ADD_FAILURE() << "Expected a subscription failure";
    } catch (const std::runtime_error &error) {
        EXPECT_NE(std::string_view(error.what())
                      .find("fixture subscription rejected"),
                  std::string_view::npos);
    }
    ASSERT_EQ(fixture.commands.size(), 1U);
    EXPECT_EQ(fixture.commands.front().method, "session.subscribe");
}

TEST(NetworkInterceptHandlerUnit, FailedInstallationReleasesSubscription) {
    InterceptFixture fixture;
    fixture.reject_install = true;
    auto operation = NetworkInterceptHandler::create(
        fixture.client, NetworkInterceptConfig::continue_all());
    auto result = boost::asio::co_spawn(fixture.ioc, operation(),
                                        boost::asio::use_future_t<>{});
    fixture.run();

    try {
        (void)result.get();
        ADD_FAILURE() << "Expected an installation failure";
    } catch (const std::runtime_error &error) {
        EXPECT_NE(
            std::string_view(error.what()).find("fixture intercept rejected"),
            std::string_view::npos);
    }
    ASSERT_EQ(fixture.commands.size(), 3U);
    EXPECT_EQ(fixture.commands[0].method, "session.subscribe");
    EXPECT_EQ(fixture.commands[1].method, "network.addIntercept");
    EXPECT_EQ(fixture.commands[2].method, "session.unsubscribe");
    EXPECT_EQ(fixture.commands[2].params.at("subscriptions"),
              boost::json::array{"sub-1"});
}

} // namespace
} // namespace bidi
