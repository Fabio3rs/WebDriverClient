import webdriverclient.bidi.automation_session;
import webdriverclient.bidi.automation_session_builder;
import webdriverclient.bidi.user_prompt_handler;
#include "test_http_server.hpp"
#include <algorithm>
import webdriverclient.deps.boost;
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <gtest/gtest.h>
import webdriverclient.logging;
#include <limits>
#include <stdexcept>

using namespace bidi;
using namespace std::chrono_literals;

TEST(AutomationSessionIntegration, TypedScriptsPreserveNumbersAndExceptions) {
    auto session = create_session()
                       .with_default_script_policy(
                           script::script_eval_policy::return_outcome)
                       .start();
    EXPECT_EQ(session.run([&]() -> boost::asio::awaitable<int> {
        co_await session.navigate("about:blank");

        const auto identity =
            session.make_function<double, double>("(input) => input");
        const auto nan = std::numeric_limits<double>::quiet_NaN();
        const auto infinity = std::numeric_limits<double>::infinity();
        EXPECT_TRUE(std::isnan(co_await identity(nan)()));
        EXPECT_EQ(co_await identity(infinity)(), infinity);
        EXPECT_EQ(co_await identity(-infinity)(), -infinity);
        const auto zero = co_await identity(-0.0)();
        EXPECT_EQ(zero, 0.0);
        EXPECT_TRUE(std::signbit(zero));

        EXPECT_FALSE(
            co_await session.evaluate_as<std::optional<int>>("undefined"));
        auto set_value = session.make_function<void>(
            "() => { globalThis.fixtureSideEffect = 42; }");
        co_await set_value()();
        EXPECT_EQ(
            co_await session.evaluate_as<int>("globalThis.fixtureSideEffect"),
            42);

        try {
            auto borrowed = session.evaluate_as<std::vector<std::string_view>>(
                "['fixture']");
            static_cast<void>(co_await borrowed());
            ADD_FAILURE() << "Expected a borrowed script result to be rejected";
        } catch (const std::runtime_error &error) {
            EXPECT_NE(
                std::string_view(error.what()).find("must own their data"),
                std::string_view::npos);
        }

        try {
            auto failing = session.evaluate_as<void>(
                "(function failHere() { throw new Error('fixture failure'); "
                "})()");
            co_await failing(boost::asio::use_awaitable_t<>{});
            ADD_FAILURE() << "Expected the JavaScript exception";
        } catch (const script::ScriptEvaluateException &error) {
            EXPECT_NE(error.details().text.find("fixture failure"),
                      std::string::npos);
            EXPECT_TRUE(std::ranges::any_of(
                error.details().stack_frames, [](const auto &frame) {
                    return frame.function_name == "failHere";
                }));
        }
        co_return 0;
    }),
              0);
}

TEST(AutomationSessionIntegration, PromptHandlerResolvesBrowserPrompt) {
    auto session = create_session().start();

    EXPECT_EQ(session.run([&]() -> boost::asio::awaitable<int> {
        co_await session.navigate("about:blank");
        auto config = UserPromptHandlerConfig::custom(
            [](const auto &params)
                -> std::optional<
                    types::browsing_context::UserPromptResolution> {
                EXPECT_EQ(params.message, "fixture prompt");
                return types::browsing_context::UserPromptResolution{
                    .accept = true, .user_text = "fixture answer"};
            });
        auto registration =
            UserPromptHandler::create(session.client(), std::move(config));
        auto handler = co_await registration();
        EXPECT_TRUE(handler->is_active());
        auto answer =
            session.evaluate_as<std::string>("prompt('fixture prompt')");
        EXPECT_EQ(co_await answer(), "fixture answer");
        co_return 0;
    }),
              0);
}

TEST(AutomationSessionIntegration, BypassCacheMakesFreshRequests) {
    std::atomic<int> cache_requests{0};
    bidi::testing::TestHttpServer server;
    server.add_handler("/page", [](const auto &) {
        return bidi::testing::HttpResponse::ok("<p>Cache fixture</p>");
    });
    server.add_handler("/cached", [&](const auto &request) {
        EXPECT_NE(request.get_header("Cache-Control"), "no-cache, no-store");
        auto response =
            bidi::testing::HttpResponse::json(std::to_string(++cache_requests));
        response.headers["Cache-Control"] = "public, max-age=3600";
        return response;
    });
    server.start();

    const auto fetch_twice = [&](AutomationSession &session, int first,
                                 int second) -> boost::asio::awaitable<int> {
        co_await session.navigate(server.base_url() + "/page");
        constexpr auto fetch =
            "fetch('/cached').then(response => response.json())";
        EXPECT_EQ(co_await session.evaluate_as<int>(fetch), first);
        EXPECT_EQ(co_await session.evaluate_as<int>(fetch), second);
        co_return 0;
    };
    {
        auto session = create_session().start();
        EXPECT_EQ(session.run([&] { return fetch_twice(session, 1, 1); }), 0);
    }
    {
        auto session = create_session().bypass_cache().start();
        EXPECT_EQ(session.run([&] { return fetch_twice(session, 2, 3); }), 0);
    }
    EXPECT_EQ(cache_requests.load(), 3);
}

TEST(AutomationSessionIntegration, BuilderScopesHeadersAndAnswersBasicAuth) {
    std::atomic<int> challenges{0};
    std::atomic<int> authenticated_requests{0};
    std::atomic<int> public_requests{0};
    bidi::testing::TestHttpServer server;
    server.add_handler("/page", [](const auto &) {
        return bidi::testing::HttpResponse::ok("<p>Authentication fixture</p>");
    });
    server.add_handler("/public", [&](const auto &request) {
        EXPECT_FALSE(request.get_header("X-Intercepted"));
        EXPECT_FALSE(request.get_header("Authorization"));
        ++public_requests;
        return bidi::testing::HttpResponse::ok("Public");
    });
    server.add_handler("/protected", [&](const auto &request) {
        EXPECT_EQ(request.get_header("X-Intercepted"), "fixture");
        EXPECT_EQ(request.get_header("X-Existing"), "preserved");
        const auto authorization = request.get_header("Authorization");
        if (!authorization) {
            ++challenges;
            return bidi::testing::HttpResponse::unauthorized("builder fixture");
        }
        EXPECT_EQ(authorization, "Basic Zml4dHVyZTpzZWNyZXQ=");
        ++authenticated_requests;
        return bidi::testing::HttpResponse::ok("Authenticated");
    });
    server.start();

    auto session =
        create_session()
            .with_intercept_patterns({types::network::UrlPatternString{
                .pattern = server.base_url() + "/protected"}})
            .with_extra_headers({{"X-Intercepted", "fixture"}})
            .with_default_auth("fixture", "secret")
            .start();
    EXPECT_EQ(session.run([&]() -> boost::asio::awaitable<int> {
        co_await session.navigate(server.base_url() + "/page")();
        EXPECT_EQ(co_await session.evaluate_as<int>(
                      "fetch('/public').then(response => response.status)")(),
                  200);
        EXPECT_EQ(
            co_await session.evaluate_as<int>(
                "fetch('/protected', {headers: {'X-Existing': 'preserved'},"
                " signal: AbortSignal.timeout(5000)})"
                ".then(response => response.status)")(),
            200);
        co_return 0;
    }),
              0);
    EXPECT_EQ(public_requests.load(), 1);
    EXPECT_EQ(challenges.load(), 1);
    EXPECT_EQ(authenticated_requests.load(), 1);
}

TEST(AutomationSessionIntegration, BuilderAppliesCustomNetworkCallbacks) {
    using namespace types::network;
    std::atomic<int> authenticated_requests{0};
    std::atomic<int> auth_callbacks{0};
    std::atomic<int> response_callbacks{0};
    bidi::testing::TestHttpServer server;
    server.add_handler("/page", [](const auto &) {
        return bidi::testing::HttpResponse::ok("<p>Custom callbacks</p>");
    });
    server.add_handler("/protected", [&](const auto &request) {
        EXPECT_EQ(request.get_header("X-Origin-Request"), "preserved");
        EXPECT_EQ(request.get_header("X-Custom-Request"), "custom");
        const auto authorization = request.get_header("Authorization");
        if (!authorization) {
            return bidi::testing::HttpResponse::unauthorized("custom fixture");
        }
        EXPECT_EQ(authorization, "Basic Zml4dHVyZTpzZWNyZXQ=");
        ++authenticated_requests;
        auto response = bidi::testing::HttpResponse::ok("Authenticated");
        response.headers["X-Origin-Response"] = "preserved";
        return response;
    });
    server.start();

    auto session =
        create_session()
            .enable_network_intercept(NetworkInterceptPolicy::ContinueAll,
                                      {InterceptPhase::BeforeRequestSent,
                                       InterceptPhase::ResponseStarted})
            .with_intercept_patterns(
                {UrlPatternString{.pattern = server.base_url() + "/protected"}})
            .with_default_auth("fallback", "unused")
            .with_before_request_handler(
                [](const BeforeRequestSentParameters &) {
                    RequestResolution result;
                    result.headers = std::vector<Header>{
                        {"X-Custom-Request", StringBytes{"custom"}}};
                    return result;
                })
            .with_response_started_handler(
                [&](const ResponseStartedParameters &params) {
                    ResponseResolution result;
                    if (params.response.status == 200) {
                        ++response_callbacks;
                        result.headers = std::vector<Header>{
                            {"X-Custom-Response", StringBytes{"custom"}}};
                    }
                    return result;
                })
            .with_auth_required_handler([&](const AuthRequiredParameters &) {
                ++auth_callbacks;
                AuthResolution result;
                result.auth_action = AuthAction::ProvideCredentials;
                result.credentials = AuthCredentials{.username = "fixture",
                                                     .password = "secret"};
                return result;
            })
            .start();
    EXPECT_EQ(session.run([&]() -> boost::asio::awaitable<int> {
        co_await session.navigate(server.base_url() + "/page")();
        EXPECT_EQ(co_await session.evaluate_as<std::string>(
                      "fetch('/protected', {headers: {'X-Origin-Request': "
                      "'preserved'},"
                      " signal: AbortSignal.timeout(5000)})"
                      ".then(async response => [response.status,"
                      " response.headers.get('X-Origin-Response'),"
                      " response.headers.get('X-Custom-Response'),"
                      " await response.text()].join('|'))")(),
                  "200|preserved|custom|Authenticated");
        co_return 0;
    }),
              0);
    EXPECT_EQ(authenticated_requests.load(), 1);
    EXPECT_EQ(auth_callbacks.load(), 1);
    EXPECT_EQ(response_callbacks.load(), 1);
}

TEST(AutomationSessionIntegration, ScopedEventsIncludeDescendantFrames) {
    std::atomic<int> scoped_requests{0};
    bidi::testing::TestHttpServer server;
    server.add_handler("/parent", [](const auto &) {
        return bidi::testing::HttpResponse::ok(
            "<iframe src='/child'></iframe>");
    });
    server.add_handler("/child", [&](const auto &request) {
        if (request.get_header("X-Scope") == "fixture") {
            ++scoped_requests;
        }
        return bidi::testing::HttpResponse::ok("<p>Child frame</p>");
    });
    server.start();

    auto session =
        create_session().with_extra_headers({{"X-Scope", "fixture"}}).start();
    EXPECT_EQ(session.run([&]() -> boost::asio::awaitable<int> {
        auto client = session.client();
        const auto root = std::string(session.context_id());
        const auto url = server.base_url() + "/parent";
        co_await session.navigate(url);
        auto other = co_await client->create_context(
            commands::browsing_context::CreateType::tab);
        co_await client->navigate(other, url);

        auto tree = co_await client->get_context_tree(root);
        const auto child = std::string(tree.at("contexts")
                                           .at(0)
                                           .at("children")
                                           .at(0)
                                           .at("context")
                                           .as_string());
        auto other_tree = co_await client->get_context_tree(other);
        const auto other_child = std::string(other_tree.at("contexts")
                                                 .at(0)
                                                 .at("children")
                                                 .at(0)
                                                 .at("context")
                                                 .as_string());
        auto observed = Task<std::string>::make(client->get_executor());
        std::vector<std::string> scope{root};
        auto registration = client->session()->subscribe_event_scoped_async(
            "log.entryAdded", std::move(scope),
            [observed](core::ParsedEvent event) {
                const auto *text = event.params.if_contains("text");
                if (text && text->is_string() &&
                    text->as_string().starts_with("fixture-")) {
                    observed.fulfill(std::string(text->as_string()));
                }
            });
        auto subscription = co_await registration();
        EXPECT_TRUE(subscription->is_active());
        EXPECT_FALSE(subscription->subscription_id().empty());

        co_await client->evaluate("console.log('fixture-other-frame')",
                                  other_child);
        co_await client->evaluate("console.log('fixture-in-scope')", child);
        EXPECT_EQ(
            co_await asyncx::timeout(observed, client->get_executor(), 2s),
            "fixture-in-scope");
        co_await client->close_context(other);
        co_return 0;
    }),
              0);
    EXPECT_EQ(scoped_requests.load(), 1);
}

TEST(AutomationSessionIntegration, BuilderAppliesScriptAndScreenshotDefaults) {
    auto session =
        create_session()
            .with_preload_scripts({{
                .function_declaration =
                    "() => { globalThis.fixturePreloaded = true; }",
                .arguments = std::nullopt,
                .sandbox = std::nullopt,
            }})
            .with_default_serialization(
                {.max_dom_depth = std::nullopt, .max_object_depth = 2})
            .with_default_ownership(types::script::ResultOwnership::Root)
            .with_default_script_policy(
                script::script_eval_policy::return_outcome)
            .with_screenshot_format("image/jpeg", 0.5)
            .auto_subscribe_to_navigation()
            .auto_subscribe_to_user_prompts()
            .start();

    EXPECT_EQ(session.run([&]() -> boost::asio::awaitable<int> {
        co_await session.navigate("about:blank");
        EXPECT_TRUE(
            co_await session.evaluate_as<bool>("globalThis.fixturePreloaded"));
        auto evaluation = co_await session.evaluate("({nested: {value: 42}})");
        const auto &result = evaluation.at("result").as_object();
        EXPECT_TRUE(result.at("handle").is_string());
        const auto &nested = result.at("value").at(0).at(1).at("value");
        EXPECT_EQ(nested.at(0).at(1).at("value"), 42);

        const boost::json::object expected{
            {"items", boost::json::array{1, nullptr}}, {"ready", true}};
        auto structured = session.evaluate_as<boost::json::object>(
            "({items: [1, null], ready: true})");
        EXPECT_EQ(co_await structured(), expected);

        auto identity =
            session.make_function<boost::json::value, boost::json::value>(
                "function(input) { return input; }");
        auto roundtrip = identity(boost::json::value(expected));
        EXPECT_EQ(co_await roundtrip(), boost::json::value(expected));

        constexpr auto expression = "(() => { throw new Error('fixture'); })()";
        auto outcome = co_await session.evaluate_outcome(expression);
        EXPECT_TRUE(outcome.has_exception());
        try {
            auto throwing = session.evaluate_outcome(
                expression,
                script::script_eval_policy::throw_on_script_exception);
            co_await throwing();
            ADD_FAILURE() << "Expected the configured override to throw";
        } catch (const script::ScriptEvaluateException &) {
        }

        auto jpeg =
            co_await session.client()->capture_screenshot(session.context_id());
        EXPECT_TRUE(jpeg.starts_with("/9j/"));
        auto png = co_await session.client()->capture_screenshot(
            session.context_id(), std::nullopt,
            types::browsing_context::ImageFormat{.type = "image/png",
                                                 .quality = std::nullopt});
        EXPECT_TRUE(png.starts_with("iVBORw0KGgo"));
        co_return 0;
    }),
              0);
}

TEST(AutomationSessionIntegration, WaitForElementUsesBrowserObservation) {
    AutomationSession session = AutomationSession::start();

    const auto result =
        session.run([&session]() -> boost::asio::awaitable<int> {
            co_await session.navigate("http://localhost:8080");

            EXPECT_TRUE(co_await session.wait_for_element("h1", 100ms));
            EXPECT_TRUE(co_await session.wait_for_element(
                "//*[@id='new-timed-element']", 2s,
                ElementSelectorType::xpath));
            EXPECT_FALSE(
                co_await session.wait_for_element("#does-not-exist", 10ms));
            co_return 0;
        });

    EXPECT_EQ(result, 0);
}

TEST(AutomationSessionIntegration,
     WaitForElementObservesTextAndRootReplacement) {
    AutomationSession session = AutomationSession::start();
    EXPECT_EQ(session.run([&]() -> boost::asio::awaitable<int> {
        co_await session.navigate("about:blank");
        EXPECT_TRUE(co_await session.evaluate_as<bool>(R"js(
            (() => {
                const OriginalObserver = MutationObserver;
                const originalSetTimeout = globalThis.setTimeout.bind(globalThis);
                globalThis.waitProbe = {onObserve: null, deadlines: 0, active: 0};
                globalThis.MutationObserver = class extends OriginalObserver {
                    observe(target, options) {
                        super.observe(target, options);
                        ++waitProbe.active;
                        if (waitProbe.onObserve) {
                            queueMicrotask(waitProbe.onObserve);
                            waitProbe.onObserve = null;
                        }
                    }
                    disconnect() {
                        --waitProbe.active;
                        super.disconnect();
                    }
                };
                globalThis.setTimeout = (callback, delay) => originalSetTimeout(() => {
                    ++waitProbe.deadlines;
                    callback();
                }, delay);
                document.body.innerHTML = "<h1>pending</h1>";
                waitProbe.onObserve = () => {
                    document.querySelector("h1").firstChild.data = "ready";
                };
                return true;
            })()
        )js"));

        EXPECT_TRUE(co_await session.wait_for_element(
            "//h1[text()='ready']", 500ms, ElementSelectorType::xpath));
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.deadlines"), 0);
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.active"), 0);

        EXPECT_TRUE(co_await session.evaluate_as<bool>(R"js(
            (() => {
                waitProbe.onObserve = () => {
                    const replacement = document.createElement("html");
                    replacement.innerHTML = "<body><main id='replacement'></main></body>";
                    document.replaceChild(replacement, document.documentElement);
                };
                return true;
            })()
        )js"));
        EXPECT_TRUE(co_await session.wait_for_element("#replacement", 500ms));
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.deadlines"), 0);
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.active"), 0);

        auto invalid = session.wait_for_element("[", 500ms);
        try {
            co_await invalid();
            ADD_FAILURE() << "Expected an invalid selector to fail";
        } catch (const script::ScriptEvaluateException &) {
        }
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.active"), 0);
        EXPECT_FALSE(co_await session.wait_for_element("#missing", 10ms));
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.deadlines"), 1);
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.active"), 0);
        co_return 0;
    }),
              0);
}

TEST(AutomationSessionIntegration,
     CancellingOneElementWaitDisconnectsOnlyItsObserver) {
    AutomationSession session = AutomationSession::start();
    EXPECT_EQ(session.run([&]() -> boost::asio::awaitable<int> {
        co_await session.navigate("about:blank");
        EXPECT_TRUE(co_await session.evaluate_as<bool>(R"js(
            (() => {
                const Observer = MutationObserver;
                let observed;
                globalThis.waitProbe = {
                    active: 0,
                    started: new Promise(resolve => { observed = resolve; })
                };
                globalThis.MutationObserver = class extends Observer {
                    observe(target, options) {
                        super.observe(target, options);
                        if (++waitProbe.active === 2) observed(true);
                    }
                    disconnect() {
                        --waitProbe.active;
                        super.disconnect();
                    }
                };
                return true;
            })()
        )js"));

        auto first = session.wait_for_element("#first", 30s);
        auto second = session.wait_for_element("#second", 30s);
        first.await();
        second.await();
        co_await session.client()->call_function(
            "() => waitProbe.started", session.context_id(), {}, true)();

        first.request_stop();
        const auto cancelled = co_await asyncx::as_expected(first);
        EXPECT_EQ(cancelled,
                  std::unexpected(boost::asio::error::make_error_code(
                      boost::asio::error::operation_aborted)));
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.active"), 1);

        EXPECT_TRUE(co_await session.evaluate_as<bool>(R"js(
            (() => {
                const element = document.createElement("div");
                element.id = "second";
                document.body.appendChild(element);
                return true;
            })()
        )js"));
        EXPECT_TRUE(co_await second());
        EXPECT_EQ(co_await session.evaluate_as<int>("waitProbe.active"), 0);
        co_return 0;
    }),
              0);
}

TEST(AutomationSessionIntegration, WorkflowExceptionDoesNotLeakPendings) {
    // Start a real session (blocking). Requires chromedriver / webdriver
    // available.
    AutomationSession session = AutomationSession::start();

    std::atomic<bool> taskReturned = false;

    // Run a workflow that spawns two async operations then throws.
    auto workflow = [&session, &taskReturned]() -> boost::asio::awaitable<int> {
        // Start a navigation that takes some time.
        // Should be ok.
        co_await session.navigate("http://127.0.0.1:8080/");

        session.evaluate("new Promise(r=>setTimeout(()=>r('ok'), 800))")
            .finally([&](const std::optional<boost::json::value> & /*val*/,
                         auto /*ec*/, std::exception_ptr /*ep*/) {
                // Shutdown completes the outstanding operation.
                logging::log_info("Evaluation completed in background");
                taskReturned = true;
                return true;
            });

        co_await asyncx::net::steady_timer(session.get_io_context(),
                                           std::chrono::milliseconds(100))
            .async_wait(asyncx::net::use_awaitable_t<>{});

        // Immediately throw to simulate workflow failure
        throw std::runtime_error("simulated workflow failure");
        co_return 0;
    };

    // Expect run to propagate exception (header documents run may rethrow)
    EXPECT_THROW(session.run(workflow), std::exception);

    EXPECT_TRUE(taskReturned.load());
}
