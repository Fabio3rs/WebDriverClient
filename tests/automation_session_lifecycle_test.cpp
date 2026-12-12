import webdriverclient.bidi.automation_session;
import webdriverclient.bidi.automation_session_builder;
import webdriverclient.bidi.session_threaded;
#include "test_http_server.hpp"

#include <gtest/gtest.h>

namespace bidi {
namespace {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace ws = beast::websocket;
using net::ip::tcp;
using namespace std::chrono_literals;
using testing::HttpRequest;
using testing::HttpResponse;
using testing::TestHttpServer;

struct ElementWaitProbe {
    std::atomic<std::shared_ptr<Task<void>>> installing;
    std::atomic<bool> received_install{false};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> disowned{false};
    std::atomic<bool> cache_restore_rejected{false};
};

auto serve_bidi_connection(tcp::acceptor &acceptor,
                           std::atomic<int> &close_frames,
                           bool expect_configuration = false,
                           ElementWaitProbe *element_wait = nullptr,
                           std::string_view rejected_method = {})
    -> net::awaitable<void> {
    ws::stream<tcp::socket> peer(
        co_await acceptor.async_accept(net::use_awaitable_t<>{}));
    peer.control_callback([&](ws::frame_type type, beast::string_view) {
        if (type == ws::frame_type::close) {
            ++close_frames;
        }
    });
    co_await peer.async_accept(net::use_awaitable_t<>{});

    beast::flat_buffer buffer;
    int subscription_requests = 0;
    bool preload_active = false;
    bool events_active = false;
    bool cache_bypassed = false;
    bool context_open = false;
    for (;;) {
        boost::system::error_code ec;
        co_await peer.async_read(
            buffer, net::redirect_error(net::use_awaitable_t<>{}, ec));
        if (ec) {
            EXPECT_EQ(ec, ws::error::closed);
            EXPECT_FALSE(preload_active);
            EXPECT_FALSE(events_active);
            EXPECT_FALSE(cache_bypassed);
            EXPECT_FALSE(context_open);
            co_return;
        }
        auto command =
            boost::json::parse(beast::buffers_to_string(buffer.data()));
        buffer.consume(buffer.size());
        const auto &method = command.at("method").as_string();
        const auto &params = command.at("params");
        if (method == rejected_method) {
            const auto response = boost::json::serialize(boost::json::object{
                {"type", "error"},
                {"id", command.at("id")},
                {"error", "unknown error"},
                {"message", "fixture rejected initialization"}});
            co_await peer.async_write(net::buffer(response),
                                      net::use_awaitable_t<>{});
            continue;
        }
        boost::json::object result;
        bool reject_cache_restore = false;
        if (method == "browsingContext.create") {
            EXPECT_FALSE(context_open);
            context_open = true;
            EXPECT_EQ(preload_active, expect_configuration);
            EXPECT_EQ(events_active, expect_configuration);
            result["context"] = "fixture-context";
        } else if (method == "browsingContext.close") {
            EXPECT_TRUE(context_open);
            EXPECT_EQ(params.at("context"), "fixture-context");
            EXPECT_FALSE(preload_active);
            EXPECT_FALSE(cache_bypassed);
            if (element_wait && element_wait->received_install.load()) {
                EXPECT_TRUE(element_wait->disowned.load());
            }
            context_open = false;
        } else if (method == "script.callFunction" && element_wait) {
            if (params.at("target").as_object().contains("context")) {
                auto installing = element_wait->installing.exchange(nullptr);
                EXPECT_TRUE(installing);
                if (installing) {
                    element_wait->received_install = true;
                    installing->fulfill();
                    installing.reset();
                }
                net::steady_timer delay(co_await net::this_coro::executor_t{},
                                        25ms);
                co_await delay.async_wait(net::use_awaitable_t<>{});
                result = {{"type", "success"},
                          {"realm", "fixture-realm"},
                          {"result",
                           boost::json::object{{"type", "object"},
                                               {"handle", "closing-wait"}}}};
            } else {
                EXPECT_EQ(params.at("target").at("realm"), "fixture-realm");
                EXPECT_EQ(params.at("arguments").at(0).at("handle"),
                          "closing-wait");
                EXPECT_FALSE(params.at("awaitPromise").as_bool());
                EXPECT_TRUE(context_open);
                element_wait->cancelled = true;
            }
        } else if (method == "script.disown" && element_wait) {
            EXPECT_TRUE(context_open);
            EXPECT_TRUE(element_wait->cancelled.load());
            EXPECT_EQ(params.at("target").at("realm"), "fixture-realm");
            EXPECT_EQ(params.at("handles"), boost::json::array{"closing-wait"});
            element_wait->disowned = true;
        } else if (method == "script.addPreloadScript") {
            EXPECT_FALSE(preload_active);
            EXPECT_EQ(params.at("sandbox"), "fixture-sandbox");
            EXPECT_EQ(params.at("arguments").at(0).at("value").at("channel"),
                      "fixture-channel");
            result["script"] = "fixture-preload";
            preload_active = true;
        } else if (method == "script.removePreloadScript") {
            EXPECT_TRUE(preload_active);
            EXPECT_EQ(params.at("script"), "fixture-preload");
            preload_active = false;
        } else if (method == "session.subscribe") {
            const auto expected_events =
                expect_configuration
                    ? boost::json::array{"browsingContext.navigationStarted",
                                         "browsingContext.domContentLoaded",
                                         "browsingContext.load",
                                         "browsingContext.fragmentNavigated",
                                         "browsingContext.userPromptOpened",
                                         "browsingContext.userPromptClosed"}
                    : boost::json::array{"log.entryAdded"};
            ++subscription_requests;
            EXPECT_FALSE(events_active);
            EXPECT_EQ(params.at("events"), expected_events);
            result["subscription"] = "fixture-subscription";
            events_active = true;
        } else if (method == "session.unsubscribe") {
            EXPECT_TRUE(events_active);
            EXPECT_EQ(params.at("subscriptions"),
                      boost::json::array{"fixture-subscription"});
            events_active = false;
        } else if (method == "browsingContext.setViewport") {
            const auto &viewport = command.at("params").at("viewport");
            EXPECT_EQ(viewport.at("width"), 800);
            EXPECT_EQ(viewport.at("height"), 600);
        } else if (method == "browsingContext.navigate") {
            EXPECT_EQ(cache_bypassed, expect_configuration);
            EXPECT_EQ(command.at("params").at("wait"), "interactive");
            result["navigation"] = "fixture-navigation";
            result["url"] = "about:blank";
        } else if (method == "network.setCacheBehavior") {
            EXPECT_TRUE(expect_configuration);
            EXPECT_EQ(params.at("contexts"),
                      boost::json::array{"fixture-context"});
            EXPECT_EQ(params.at("cacheBehavior"),
                      cache_bypassed ? "default" : "bypass");
            cache_bypassed = !cache_bypassed;
            if (element_wait && !cache_bypassed) {
                reject_cache_restore = true;
                element_wait->cache_restore_rejected = true;
            }
        } else if (method == "test.noReply") {
            continue;
        } else if (method == "test.echo") {
            result = params.as_object();
        } else if (method == "test.subscriptionCount") {
            result["count"] = subscription_requests;
        } else if (method == "test.delayedReply") {
            net::steady_timer delay(co_await net::this_coro::executor_t{},
                                    25ms);
            co_await delay.async_wait(net::use_awaitable_t<>{});
        } else {
            ADD_FAILURE() << "Unexpected BiDi command " << method;
        }

        auto response = boost::json::serialize(
            reject_cache_restore
                ? boost::json::object{{"type", "error"},
                                      {"id", command.at("id")},
                                      {"error", "unknown error"},
                                      {"message",
                                       "fixture rejected restoring the cache"}}
                : boost::json::object{{"type", "success"},
                                      {"id", command.at("id")},
                                      {"result", std::move(result)}});
        co_await peer.async_write(net::buffer(response),
                                  net::use_awaitable_t<>{});

        if (!expect_configuration && method == "session.subscribe") {
            for (auto sequence : {1, 2}) {
                const auto event = boost::json::serialize(boost::json::object{
                    {"type", "event"},
                    {"method", "log.entryAdded"},
                    {"params", boost::json::object{{"sequence", sequence}}}});
                co_await peer.async_write(net::buffer(event),
                                          net::use_awaitable_t<>{});
            }
        }
    }
}

auto serve_bidi(tcp::acceptor &acceptor, std::atomic<int> &close_frames,
                ElementWaitProbe &element_wait) -> net::awaitable<void> {
    co_await serve_bidi_connection(acceptor, close_frames, true, &element_wait);
    co_await serve_bidi_connection(acceptor, close_frames, true);
}

void exercise_workflows(bool use_external_executor) {
    net::io_context fixture_io;
    tcp::acceptor acceptor(fixture_io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    std::atomic<int> close_frames{0};
    ElementWaitProbe closing_wait;
    int deletions = 0;
    TestHttpServer http;

    net::co_spawn(fixture_io, serve_bidi(acceptor, close_frames, closing_wait),
                  [](std::exception_ptr error) {
                      if (error) {
                          EXPECT_NO_THROW(std::rethrow_exception(error));
                      }
                  });
    std::jthread fixture_thread([&] { fixture_io.run_for(10s); });
    const auto endpoint =
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
    http.add_handler("/session", [&](const HttpRequest &request) {
        EXPECT_EQ(request.method, "POST");
        const auto payload = boost::json::parse(request.body);
        const auto &arguments = payload.at("capabilities")
                                    .at("alwaysMatch")
                                    .at("goog:chromeOptions")
                                    .at("args")
                                    .as_array();
        EXPECT_EQ(arguments,
                  (boost::json::array{"--window-size=800,600", "--headless"}));
        return HttpResponse::json(boost::json::serialize(boost::json::object{
            {"value",
             boost::json::object{
                 {"sessionId", "fixture"},
                 {"capabilities",
                  boost::json::object{{"webSocketUrl", endpoint}}}}}}));
    });
    http.add_handler("/session/fixture", [&](const HttpRequest &request) {
        EXPECT_EQ(request.method, "DELETE");
        EXPECT_EQ(close_frames.load(), 2);
        ++deletions;
        return HttpResponse::json(R"({"value":null})");
    });
    http.start();

    net::io_context external_io;
    auto external_work = net::make_work_guard(external_io);
    std::jthread external_worker;
    auto builder =
        create_session()
            .webdriver_url(http.base_url())
            .window_size(800, 600)
            .headless()
            .with_default_navigation_wait(
                commands::browsing_context::ReadinessState::interactive)
            .with_viewport(800, 600)
            .auto_subscribe_to_navigation()
            .auto_subscribe_to_user_prompts()
            .bypass_cache()
            .with_preload_scripts(
                {{.function_declaration = "channel => channel('fixture')",
                  .arguments =
                      std::vector<types::script::LocalValue>{
                          {.type = "channel",
                           .value = boost::json::object{{"channel",
                                                         "fixture-channel"}}}},
                  .sandbox = "fixture-sandbox"}})
            .with_timeout(500ms)
            .with_retry_policy({.max_attempts = 2, .base_delay = 20ms});
    if (use_external_executor) {
        builder = std::move(builder).with_io_context(external_io);
        external_worker = std::jthread([&] { external_io.run_for(10s); });
    }
    auto session = std::move(builder).start();
    EXPECT_EQ(session.get_pending_operations_timeout(), 500ms);
    EXPECT_THROW(static_cast<void>(
                     session.make_function<int>("function() { return 1; }")),
                 std::runtime_error);
    if (use_external_executor) {
        EXPECT_EQ(&session.get_io_context(), &external_io);
    }

    std::atomic<bool> completed{false};
    EXPECT_EQ(session.run([&]() -> net::awaitable<int> {
        session.client()->session()->send_command(
            "test.delayedReply", {}, [&](core::ParsedResponse response) {
                EXPECT_TRUE(response.is_success);
                completed = true;
            });
        co_return 7;
    }),
              7);
    EXPECT_TRUE(completed.load());
    EXPECT_EQ(close_frames.load(), 0);

    EXPECT_EQ(session.run([&]() -> net::awaitable<int> {
        EXPECT_EQ(session.context_id(), "fixture-context");
        auto url = co_await session.navigate("about:blank");
        EXPECT_EQ(url, "about:blank");
        co_return 8;
    }),
              8);
    EXPECT_EQ(close_frames.load(), 0);

    {
        std::promise<void> entered;
        auto active = entered.get_future();
        auto resume = Task<void>::make(session.get_io_context().get_executor());
        std::packaged_task<int()> first([&] {
            return session.run([&]() -> net::awaitable<int> {
                entered.set_value();
                co_await resume();
                co_return 13;
            });
        });
        auto result = first.get_future();
        std::jthread caller(std::move(first));
        const auto status = active.wait_for(3s);
        EXPECT_EQ(status, std::future_status::ready);
        if (status == std::future_status::ready) {
            EXPECT_THROW(session.run([]() -> net::awaitable<int> {
                ADD_FAILURE() << "A second workflow entered the active session";
                co_return 0;
            }),
                         std::logic_error);
        }
        resume.fulfill();
        EXPECT_EQ(result.get(), 13);
    }
    EXPECT_EQ(close_frames.load(), 0);

    std::atomic<bool> long_wait_completed{false};
    EXPECT_EQ(session.run([&]() -> net::awaitable<int> {
        auto core_session = session.client()->session();
        const auto executor = core_session->get_executor();
        constexpr auto browser_timeout =
            std::chrono::duration_cast<std::chrono::milliseconds>(2min);
        core_session->set_transport_sender(
            [executor, browser_timeout](
                const std::string &method, const boost::json::object &params,
                std::chrono::milliseconds timeout, auto complete) {
                if (method == "script.disown") {
                    EXPECT_EQ(params.at("target").at("realm"), "fixture-realm");
                    EXPECT_EQ(params.at("handles"),
                              boost::json::array{"fixture-wait"});
                    auto delay =
                        std::make_shared<net::steady_timer>(executor, 25ms);
                    delay->async_wait(
                        [delay, complete = std::move(complete)](auto error) {
                            if (!error) {
                                complete(true, {}, "", "");
                            }
                        });
                    return;
                }
                EXPECT_EQ(method, "script.callFunction");
                if (!params.at("awaitPromise").as_bool()) {
                    EXPECT_EQ(params.at("target").at("context"),
                              "fixture-context");
                    EXPECT_EQ(params.at("arguments")
                                  .at(2)
                                  .at("value")
                                  .to_number<std::int64_t>(),
                              browser_timeout.count());
                    EXPECT_EQ(params.at("resultOwnership"), "root");
                    complete(
                        true,
                        {{"type", "success"},
                         {"realm", "fixture-realm"},
                         {"result",
                          boost::json::object{{"type", "object"},
                                              {"handle", "fixture-wait"}}}},
                        "", "");
                    return;
                }
                EXPECT_EQ(params.at("target").at("realm"), "fixture-realm");
                EXPECT_EQ(params.at("arguments").at(0).at("handle"),
                          "fixture-wait");
                EXPECT_GT(timeout, browser_timeout);
                complete(true,
                         {{"type", "success"},
                          {"result", boost::json::object{{"type", "boolean"},
                                                         {"value", true}}}},
                         "", "");
            });
        session.wait_for_element("#long-wait", browser_timeout)
            .finally([&](auto found, auto error, std::exception_ptr failure) {
                EXPECT_EQ(found, true);
                EXPECT_FALSE(error);
                EXPECT_FALSE(failure);
                long_wait_completed = true;
            });
        co_return 12;
    }),
              12);
    EXPECT_TRUE(long_wait_completed.load());

    EXPECT_EQ(session.run([&]() -> net::awaitable<int> {
        auto core_session = session.client()->session();
        auto wait = session.wait_for_element("#cancel-during-install", 30s);
        std::vector<std::string> commands;
        core_session->set_transport_sender(
            [&](const std::string &method, const boost::json::object &params,
                std::chrono::milliseconds, auto complete) {
                commands.push_back(method);
                if (params.at("target").as_object().contains("context")) {
                    EXPECT_EQ(method, "script.callFunction");
                    wait.request_stop();
                    complete(true,
                             {{"type", "success"},
                              {"realm", "fixture-realm"},
                              {"result",
                               boost::json::object{{"type", "object"},
                                                   {"handle", "late-handle"}}}},
                             "", "");
                } else {
                    EXPECT_EQ(params.at("target").at("realm"), "fixture-realm");
                    if (method == "script.callFunction") {
                        EXPECT_FALSE(params.at("awaitPromise").as_bool());
                        EXPECT_EQ(params.at("arguments").at(0).at("handle"),
                                  "late-handle");
                    } else {
                        EXPECT_EQ(method, "script.disown");
                        EXPECT_EQ(params.at("handles"),
                                  boost::json::array{"late-handle"});
                    }
                    complete(true, {}, "", "");
                }
            });
        const auto cancelled = co_await asyncx::as_expected(wait);
        EXPECT_EQ(cancelled, std::unexpected(net::error::make_error_code(
                                 net::error::operation_aborted)));
        EXPECT_EQ(commands, (std::vector<std::string>{"script.callFunction",
                                                      "script.callFunction",
                                                      "script.disown"}));
        core_session->set_transport_sender({});
        co_return 13;
    }),
              13);

    int tree_attempts = 0;
    int navigation_attempts = 0;
    bool tree_complete = false;
    EXPECT_EQ(session.run([&]() -> net::awaitable<int> {
        auto core_session = session.client()->session();
        core_session->set_transport_sender(
            [&](const std::string &method, const boost::json::object &params,
                std::chrono::milliseconds, auto complete) {
                EXPECT_EQ(params.at(method == "browsingContext.getTree"
                                        ? "root"
                                        : "context"),
                          "fixture-context");
                if (method == "browsingContext.getTree") {
                    if (++tree_attempts == 1) {
                        complete(false, {}, "timeout",
                                 "fixture transient timeout");
                    } else {
                        complete(true, {{"contexts", boost::json::array{}}}, "",
                                 "");
                    }
                    return;
                }
                EXPECT_EQ(method, "browsingContext.navigate");
                ++navigation_attempts;
                complete(false, {}, "timeout", "fixture navigation timeout");
            });
        session.client()
            ->get_context_tree(session.context_id())
            .finally([&](std::optional<boost::json::object> value,
                         std::optional<asyncx::EC> ec,
                         std::exception_ptr failure) {
                EXPECT_FALSE(ec);
                EXPECT_FALSE(failure);
                ASSERT_TRUE(value);
                EXPECT_TRUE(value->at("contexts").is_array());
                tree_complete = true;
            });
        co_return 10;
    }),
              10);
    EXPECT_TRUE(tree_complete);
    EXPECT_EQ(tree_attempts, 2);

    EXPECT_EQ(session.run([&]() -> net::awaitable<int> {
        try {
            co_await session.navigate("about:blank");
            ADD_FAILURE() << "Expected the navigation attempt to time out";
        } catch (const boost::system::system_error &error) {
            EXPECT_EQ(error.code(), net::error::timed_out);
        }
        session.client()->session()->set_transport_sender({});
        co_return 11;
    }),
              11);
    EXPECT_EQ(navigation_attempts, 1);

    std::atomic<bool> unfinished_cancelled{false};
    const auto drain_started = std::chrono::steady_clock::now();
    EXPECT_EQ(session.run([&]() -> net::awaitable<int> {
        session.client()->session()->send_command(
            "test.noReply", {},
            [&](core::ParsedResponse response) {
                EXPECT_EQ(response.error_code_raw, "cancelled");
                unfinished_cancelled = true;
            },
            30s);
        co_return 12;
    }),
              12);
    const auto drain_elapsed = std::chrono::steady_clock::now() - drain_started;
    EXPECT_GE(drain_elapsed, 500ms);
    EXPECT_LT(drain_elapsed, 3s);
    EXPECT_FALSE(unfinished_cancelled.load());
    EXPECT_EQ(close_frames.load(), 0);

    std::atomic<bool> cancelled{false};
    std::atomic<bool> rejected_during_cleanup{false};
    std::atomic<bool> element_wait_completed{false};
    try {
        session.run([&]() -> net::awaitable<int> {
            auto retained = session.client();
            retained->session()->send_command(
                "test.noReply", {},
                [&, retained](core::ParsedResponse response) {
                    EXPECT_EQ(response.error_code_raw, "cancelled");
                    cancelled = true;
                    retained->async_send(
                        "test.commandDuringCleanup", {},
                        [&](boost::system::error_code error,
                            boost::json::object) {
                            EXPECT_EQ(error, net::error::operation_aborted);
                            rejected_during_cleanup = true;
                        });
                });
            auto started = std::make_shared<Task<void>>(
                Task<void>::make(retained->get_executor()));
            closing_wait.installing.store(started);
            session.wait_for_element("#close-during-install", 30s)
                .finally(
                    [&](auto found, auto error, std::exception_ptr failure) {
                        EXPECT_FALSE(found);
                        EXPECT_FALSE(failure);
                        EXPECT_EQ(error, net::error::operation_aborted);
                        element_wait_completed = true;
                    });
            co_await (*started)();
            throw std::runtime_error("fixture workflow error");
            co_return 0;
        });
        ADD_FAILURE() << "Expected workflow failure";
    } catch (const std::runtime_error &error) {
        EXPECT_STREQ(error.what(), "fixture workflow error");
    }
    EXPECT_TRUE(cancelled.load());
    EXPECT_TRUE(rejected_during_cleanup.load());
    EXPECT_TRUE(element_wait_completed.load());
    EXPECT_TRUE(closing_wait.disowned.load());
    EXPECT_TRUE(closing_wait.cache_restore_rejected.load());
    EXPECT_TRUE(unfinished_cancelled.load());
    EXPECT_EQ(close_frames.load(), 1);

    std::shared_ptr<Client> retained_client;
    EXPECT_EQ(session.run([&]() -> net::awaitable<int> {
        retained_client = session.client();
        co_return 9;
    }),
              9);
    auto retained_core = retained_client->session();
    session.cleanup();
    session.cleanup();
    EXPECT_TRUE(session.is_cleaned_up());
    retained_client.reset();
    retained_core.reset();

    if (use_external_executor) {
        std::promise<void> marker;
        auto done = marker.get_future();
        net::post(external_io, [marker = std::move(marker)]() mutable {
            marker.set_value();
        });
        EXPECT_EQ(done.wait_for(1s), std::future_status::ready);
        external_work.reset();
        external_worker.join();
    }

    http.stop();
    fixture_thread.join();
    EXPECT_EQ(deletions, 1);
}

TEST(AutomationSessionLifecycle,
     DrainsSuccessAndReconnectsAfterWorkflowFailure) {
    exercise_workflows(false);
}

TEST(AutomationSessionLifecycle, BorrowedExecutorContinuesAfterCleanup) {
    exercise_workflows(true);
}

TEST(AutomationSessionLifecycle, ReleasedOnExecutorClosesBeforeHttpDelete) {
    struct ReleaseCase {
        bool borrowed;
        bool move_assignment;
    };
    const ReleaseCase cases[]{
        {false, false}, {true, false}, {false, true}, {true, true}};
    for (const auto &[borrowed, move_assignment] : cases) {
        SCOPED_TRACE(
            ::testing::PrintToString(std::pair{borrowed, move_assignment}));
        net::io_context fixture_io;
        tcp::acceptor acceptor(fixture_io,
                               {net::ip::address_v4::loopback(), 0});
        std::atomic<int> close_frames{0};
        auto closed = net::co_spawn(
            fixture_io, serve_bidi_connection(acceptor, close_frames),
            net::use_future_t<>{});
        const auto endpoint = "ws://127.0.0.1:" +
                              std::to_string(acceptor.local_endpoint().port());
        std::jthread fixture_thread([&] { fixture_io.run_for(5s); });

        std::promise<void> deleted;
        auto deletion = deleted.get_future();
        TestHttpServer http;
        http.add_handler("/session", [&](const HttpRequest &) {
            return HttpResponse::json(
                boost::json::serialize(boost::json::object{
                    {"value",
                     boost::json::object{
                         {"sessionId", "worker-release"},
                         {"capabilities",
                          boost::json::object{{"webSocketUrl", endpoint}}}}}}));
        });
        http.add_handler("/session/worker-release",
                         [&](const HttpRequest &request) {
                             EXPECT_EQ(request.method, "DELETE");
                             EXPECT_EQ(close_frames.load(), 1);
                             deleted.set_value();
                             return HttpResponse::json(R"({"value":null})");
                         });
        http.start();

        net::io_context external_io;
        auto work = net::make_work_guard(external_io);
        std::jthread external_worker;
        auto builder = create_session().webdriver_url(http.base_url());
        if (borrowed) {
            builder = std::move(builder).with_io_context(external_io);
            external_worker = std::jthread([&] { external_io.run_for(5s); });
        }
        auto moved_from = std::move(builder).start();
        auto session =
            std::make_unique<AutomationSession>(std::move(moved_from));
        EXPECT_EQ(session->run([]() -> net::awaitable<int> { co_return 1; }),
                  1);

        auto executor = session->get_io_context().get_executor();
        net::post(executor,
                  [owner = std::move(session), empty = std::move(moved_from),
                   move_assignment]() mutable {
                      if (move_assignment) {
                          *owner = std::move(empty);
                      }
                      owner.reset();
                  });
        ASSERT_EQ(deletion.wait_for(5s), std::future_status::ready);
        ASSERT_EQ(closed.wait_for(5s), std::future_status::ready);
        EXPECT_NO_THROW(closed.get());
        if (borrowed) {
            std::promise<void> marker;
            auto completed = marker.get_future();
            net::post(external_io, [marker = std::move(marker)]() mutable {
                marker.set_value();
            });
            EXPECT_EQ(completed.wait_for(1s), std::future_status::ready);
        }
        work.reset();
    }
}

TEST(AutomationSessionLifecycle, InitializationRejectionsPreserveBrowserError) {
    for (const std::string_view method :
         {"session.subscribe", "script.addPreloadScript",
          "browsingContext.create"}) {
        SCOPED_TRACE(method);
        net::io_context fixture_io;
        tcp::acceptor acceptor(fixture_io,
                               {net::ip::address_v4::loopback(), 0});
        std::atomic<int> close_frames{0};
        std::atomic<int> deletions{0};
        net::co_spawn(fixture_io,
                      serve_bidi_connection(acceptor, close_frames, true,
                                            nullptr, method),
                      [](std::exception_ptr error) {
                          if (error) {
                              EXPECT_NO_THROW(std::rethrow_exception(error));
                          }
                      });
        const auto endpoint = "ws://127.0.0.1:" +
                              std::to_string(acceptor.local_endpoint().port());
        std::jthread fixture_thread([&] { fixture_io.run_for(5s); });
        TestHttpServer http;
        http.add_handler("/session", [&](const HttpRequest &) {
            return HttpResponse::json(
                boost::json::serialize(boost::json::object{
                    {"value",
                     boost::json::object{
                         {"sessionId", "initialization"},
                         {"capabilities",
                          boost::json::object{{"webSocketUrl", endpoint}}}}}}));
        });
        http.add_handler("/session/initialization",
                         [&](const HttpRequest &request) {
                             EXPECT_EQ(request.method, "DELETE");
                             EXPECT_EQ(close_frames.load(), 1);
                             ++deletions;
                             return HttpResponse::json(R"({"value":null})");
                         });
        http.start();

        auto session =
            create_session()
                .webdriver_url(http.base_url())
                .auto_subscribe_to_navigation()
                .auto_subscribe_to_user_prompts()
                .with_preload_scripts(
                    {{.function_declaration = "channel => channel('fixture')",
                      .arguments =
                          std::vector<types::script::LocalValue>{
                              {.type = "channel",
                               .value =
                                   boost::json::object{
                                       {"channel", "fixture-channel"}}}},
                      .sandbox = "fixture-sandbox"}})
                .with_timeout(500ms)
                .start();
        try {
            session.run([]() -> net::awaitable<int> {
                ADD_FAILURE() << "The workflow ran after initialization failed";
                co_return 0;
            });
            ADD_FAILURE() << "Expected the browser's initialization error";
        } catch (const std::runtime_error &error) {
            const std::string_view detail(error.what());
            EXPECT_TRUE(detail.starts_with(method)) << detail;
            EXPECT_TRUE(detail.ends_with("fixture rejected initialization"))
                << detail;
        }
        EXPECT_EQ(close_frames.load(), 1);
        session.cleanup();
        session.cleanup();
        EXPECT_EQ(deletions.load(), 1);
    }
}

TEST(AutomationSessionLifecycle, HeadlessPresetComposesWithExplicitArguments) {
    struct BrowserArguments {
        std::vector<std::string> supplied;
        bool headless;
        boost::json::array expected;
    };
    const std::vector<BrowserArguments> cases{
        {{"--window-size=800,600", "--headless=new"},
         true,
         {"--window-size=800,600", "--headless=new"}},
        {{"headless=new", "--user-agent=fixture"},
         true,
         {"headless=new", "--user-agent=fixture"}},
        {{" \theadless=new \t"}, true, {" \theadless=new \t"}},
        {{"--headless"}, true, {"--headless"}},
        {{"--headless-fixture"}, true, {"--headless-fixture", "--headless"}},
        {{"--headless=new"}, false, {"--headless=new"}},
        {{"--disable-gpu"}, false, {"--disable-gpu"}},
    };
    for (const auto &test : cases) {
        SCOPED_TRACE(test.supplied.front());
        std::atomic<int> deletions{0};
        TestHttpServer http;
        http.add_handler("/session", [&](const HttpRequest &request) {
            EXPECT_EQ(request.method, "POST");
            const auto payload = boost::json::parse(request.body);
            EXPECT_EQ(payload.at("capabilities")
                          .at("alwaysMatch")
                          .at("goog:chromeOptions")
                          .at("args"),
                      test.expected);
            return HttpResponse::json(
                R"({"value":{"sessionId":"args","capabilities":{"webSocketUrl":"ws://127.0.0.1:1"}}})");
        });
        http.add_handler("/session/args", [&](const HttpRequest &request) {
            EXPECT_EQ(request.method, "DELETE");
            ++deletions;
            return HttpResponse::json(R"({"value":null})");
        });
        http.start();
        {
            auto session = create_session()
                               .webdriver_url(http.base_url())
                               .headless(test.headless)
                               .with_browser_args(test.supplied)
                               .start();
        }
        {
            auto builder = connect_to(http.base_url());
            if (test.headless) {
                builder = builder.headless();
            }
            auto [url, owner] =
                builder.with_args(test.supplied).get_websocket_url();
            EXPECT_EQ(url, "ws://127.0.0.1:1");
            EXPECT_TRUE(owner);
        }
        http.stop();
        EXPECT_EQ(deletions.load(), 2);
    }
}

TEST(AutomationSessionLifecycle, BrowserArgumentPresetsReachDriver) {
    TestHttpServer http;
    http.add_handler("/session", [](const HttpRequest &request) {
        EXPECT_EQ(request.method, "POST");
        const auto payload = boost::json::parse(request.body);
        EXPECT_EQ(payload.at("capabilities")
                      .at("alwaysMatch")
                      .at("goog:chromeOptions")
                      .at("args"),
                  (boost::json::array{"--app=about:blank", "--lang=en-US",
                                      "--no-sandbox", "--disable-gpu",
                                      "--user-agent=fixture"}));
        return HttpResponse::json(
            R"({"value":{"sessionId":"presets","capabilities":{"webSocketUrl":"ws://127.0.0.1:1"}}})");
    });
    http.add_handler("/session/presets", [](const HttpRequest &request) {
        EXPECT_EQ(request.method, "DELETE");
        return HttpResponse::json(R"({"value":null})");
    });
    http.start();

    const auto base = create_session()
                          .webdriver_url(http.base_url())
                          .headless(false)
                          .with_browser_args({"--discarded"})
                          .with_browser_args({"--app=about:blank"});
    auto session = base.append_browser_args({"--lang=en-US"})
                       .no_sandbox()
                       .disable_gpu()
                       .user_agent("fixture")
                       .start();
    EXPECT_EQ(session.config().browser_args,
              (std::vector<std::string>{"--app=about:blank", "--lang=en-US",
                                        "--no-sandbox", "--disable-gpu",
                                        "--user-agent=fixture"}));
}

TEST(AutomationSessionLifecycle, ClassicMoveTransfersSingleDelete) {
    int deletions = 0;
    TestHttpServer http;
    http.add_handler("/session", [](const HttpRequest &) {
        return HttpResponse::json(R"({"value":{"sessionId":"classic"}})");
    });
    http.add_handler("/session/classic", [&](const HttpRequest &request) {
        EXPECT_EQ(request.method, "DELETE");
        ++deletions;
        return HttpResponse::json(R"({"value":null})");
    });
    http.start();

    {
        WebDriver original;
        original.webDriverUrl = http.base_url();
        original.connect();
        auto moved = std::move(original);
        EXPECT_TRUE(original.sessionId.empty());
        EXPECT_EQ(moved.sessionId, "classic");
        moved.quit();
        EXPECT_TRUE(moved.sessionId.empty());
        moved.quit();
    }

    http.stop();
    EXPECT_EQ(deletions, 1);
}

TEST(AutomationSessionLifecycle,
     ConnectionBuilderKeepsHttpSessionUntilWebSocketCloses) {
    net::io_context fixture_io;
    tcp::acceptor acceptor(fixture_io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    std::atomic<int> close_frames{0};
    std::atomic<int> creations{0};
    std::promise<void> deleted;
    auto deletion = deleted.get_future();
    TestHttpServer http;

    net::co_spawn(fixture_io, serve_bidi_connection(acceptor, close_frames),
                  [](std::exception_ptr error) {
                      if (error) {
                          EXPECT_NO_THROW(std::rethrow_exception(error));
                      }
                  });
    std::jthread fixture_thread([&] { fixture_io.run_for(10s); });
    const auto endpoint =
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
    http.add_handler("/session", [&](const HttpRequest &) {
        ++creations;
        return HttpResponse::json(boost::json::serialize(boost::json::object{
            {"value",
             boost::json::object{
                 {"sessionId", "builder"},
                 {"capabilities",
                  boost::json::object{{"webSocketUrl", endpoint}}}}}}));
    });
    http.add_handler("/session/builder", [&](const HttpRequest &request) {
        EXPECT_EQ(request.method, "DELETE");
        EXPECT_EQ(close_frames.load(), 1);
        deleted.set_value();
        return HttpResponse::json(R"({"value":null})");
    });
    http.start();

    net::io_context client_io;
    auto work = net::make_work_guard(client_io);
    auto connected = [&] {
        auto operation = connect_to(http.base_url()).connect(client_io);
        EXPECT_EQ(creations.load(), 0);
        return operation.as_boost_future();
    }();
    std::jthread client_thread([&] { client_io.run_for(10s); });

    ASSERT_EQ(connected.wait_for(5s), std::future_status::ready);
    auto client = connected.get();
    ASSERT_TRUE(client);
    EXPECT_EQ(creations.load(), 1);
    EXPECT_EQ(deletion.wait_for(0ms), std::future_status::timeout);
    client.reset();
    EXPECT_EQ(deletion.wait_for(5s), std::future_status::ready);

    work.reset();
    client_thread.join();
    fixture_thread.join();
    http.stop();
}

TEST(AutomationSessionLifecycle,
     CancelledHttpHandshakeDeletesSessionBeforeCompleting) {
    std::promise<void> request_started;
    auto started = request_started.get_future();
    std::promise<void> resume_request;
    auto resume = resume_request.get_future();
    std::atomic<int> deletions{0};
    TestHttpServer http;
    http.add_handler("/session", [&](const HttpRequest &request) {
        EXPECT_EQ(request.method, "POST");
        request_started.set_value();
        EXPECT_EQ(resume.wait_for(5s), std::future_status::ready);
        return HttpResponse::json(
            R"({"value":{"sessionId":"cancelled","capabilities":{"webSocketUrl":"ws://127.0.0.1:1"}}})");
    });
    http.add_handler("/session/cancelled", [&](const HttpRequest &request) {
        EXPECT_EQ(request.method, "DELETE");
        ++deletions;
        return HttpResponse::json(R"({"value":null})");
    });
    http.start();

    net::io_context io;
    auto operation = connect_to(http.base_url()).connect(io);
    auto result = operation.as_boost_future();
    std::jthread worker([&] { io.run(); });
    EXPECT_EQ(started.wait_for(5s), std::future_status::ready);
    operation.request_stop();
    EXPECT_EQ(result.wait_for(0s), std::future_status::timeout);
    resume_request.set_value();

    ASSERT_EQ(result.wait_for(5s), std::future_status::ready);
    // Synchronize with destruction of the promise on the I/O thread.
    worker.join();
    try {
        (void)result.get();
        ADD_FAILURE() << "Expected cancellation after the HTTP response";
    } catch (const boost::system::system_error &error) {
        EXPECT_EQ(error.code(), net::error::operation_aborted);
    }
    EXPECT_EQ(deletions.load(), 1);
}

TEST(AutomationSessionLifecycle, ThreadedAdapterUsesSharedWebSocketLifecycle) {
    net::io_context fixture_io;
    tcp::acceptor acceptor(fixture_io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    std::atomic<int> close_frames{0};
    auto closed =
        net::co_spawn(fixture_io, serve_bidi_connection(acceptor, close_frames),
                      net::use_future_t<>{});
    std::jthread fixture_thread([&] { fixture_io.run_for(10s); });
    const auto endpoint =
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());

    auto threading = std::make_shared<core::ThreadingContext>(2, 1);
    auto client = std::make_shared<core::ThreadedBiDiSession>(threading);
    auto connected = client->async_connect(endpoint);
    ASSERT_EQ(connected.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(connected.get());
    EXPECT_TRUE(
        client->send_command_await("test.delayedReply", {}, 1s).empty());

    auto operation = [&] {
        boost::json::monotonic_resource arena;
        boost::json::object params{boost::json::storage_ptr{&arena}};
        params["nested"] = boost::json::array{"arena payload"};
        return client->send_command_awaitable("test.echo", std::move(params));
    }();
    auto response = net::co_spawn(threading->get_io_executor(),
                                  std::move(operation), net::use_future_t<>{});
    ASSERT_EQ(response.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(
        response.get(),
        (boost::json::object{{"nested", boost::json::array{"arena payload"}}}));

    client->disconnect();
    ASSERT_EQ(closed.wait_for(5s), std::future_status::ready);
    EXPECT_NO_THROW(closed.get());
    EXPECT_EQ(close_frames.load(), 1);
}

TEST(AutomationSessionLifecycle, ThreadingContextCanBeReleasedByIoWorker) {
    auto context = std::make_shared<core::ThreadingContext>(1, 1);
    std::promise<void> released;
    auto completion = released.get_future();
    context->post_io(
        [owner = std::move(context), released = std::move(released)]() mutable {
            owner.reset();
            released.set_value();
        });
    ASSERT_EQ(completion.wait_for(5s), std::future_status::ready);
    EXPECT_NO_THROW(completion.get());
}

TEST(AutomationSessionLifecycle, AdapterReleasedOnCpuDrainsItsConnection) {
    net::io_context fixture_io;
    tcp::acceptor acceptor(fixture_io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    std::atomic<int> close_frames{0};
    auto closed =
        net::co_spawn(fixture_io, serve_bidi_connection(acceptor, close_frames),
                      net::use_future_t<>{});
    std::jthread fixture_thread([&] { fixture_io.run_for(10s); });
    const auto endpoint =
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());

    auto context = std::make_shared<core::ThreadingContext>(1, 1);
    auto client = std::make_shared<core::ThreadedBiDiSession>(context);
    auto connected = client->async_connect(endpoint);
    ASSERT_EQ(connected.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(connected.get());

    std::promise<void> released;
    auto completion = released.get_future();
    context->post_cpu([client = std::move(client), owner = std::move(context),
                       released = std::move(released)]() mutable {
        client.reset();
        owner.reset();
        released.set_value();
    });
    ASSERT_EQ(completion.wait_for(5s), std::future_status::ready);
    EXPECT_NO_THROW(completion.get());
    ASSERT_EQ(closed.wait_for(5s), std::future_status::ready);
    EXPECT_NO_THROW(closed.get());
    EXPECT_EQ(close_frames.load(), 1);
}

TEST(AutomationSessionLifecycle, PoolStopReleasesQueuedAdapterShutdown) {
    auto destroyed = std::make_shared<std::promise<void>>();
    auto completion = destroyed->get_future();
    auto context = std::shared_ptr<core::ThreadingContext>(
        new core::ThreadingContext(1, 1),
        [destroyed](core::ThreadingContext *context) {
            delete context;
            destroyed->set_value();
        });
    auto client = std::make_shared<core::ThreadedBiDiSession>(context);

    std::promise<void> paused;
    auto ready = paused.get_future();
    std::promise<void> resume;
    auto unpaused = resume.get_future();
    context->post_io(
        [paused = std::move(paused), unpaused = std::move(unpaused)]() mutable {
            paused.set_value();
            (void)unpaused.wait_for(10s);
        });
    EXPECT_EQ(ready.wait_for(5s), std::future_status::ready);

    client.reset();
    context->post_cpu([owner = std::move(context)] { owner->stop(); });
    const auto status = completion.wait_for(5s);
    resume.set_value();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_NO_THROW(completion.get());
}

TEST(AutomationSessionLifecycle, ThreadedAdapterPreservesCallbackState) {
    net::io_context fixture_io;
    tcp::acceptor acceptor(fixture_io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    std::atomic<int> close_frames{0};
    auto closed =
        net::co_spawn(fixture_io, serve_bidi_connection(acceptor, close_frames),
                      net::use_future_t<>{});
    std::jthread fixture_thread([&] { fixture_io.run_for(10s); });

    auto threading = std::make_shared<core::ThreadingContext>(2, 2);
    auto client = std::make_shared<core::ThreadedBiDiSession>(threading);
    auto connected = client->async_connect(
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()));
    ASSERT_EQ(connected.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(connected.get());

    auto callback_result = std::make_shared<std::promise<int>>();
    auto delivered = callback_result->get_future();
    auto subscription = client->subscribe(
        "log.entryAdded", std::nullopt,
        [callback_result, progress = 0, io = threading->get_io_executor(),
         cpu = threading->get_cpu_executor()](const auto &method,
                                              const auto &params) mutable {
            EXPECT_EQ(method, "log.entryAdded");
            EXPECT_FALSE(io.running_in_this_thread());
            EXPECT_TRUE(cpu.running_in_this_thread());
            ++progress;
            if (params.at("sequence") == 2) {
                callback_result->set_value(progress);
            }
        });
    ASSERT_EQ(delivered.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(delivered.get(), 2);

    client->disconnect();
    ASSERT_EQ(closed.wait_for(5s), std::future_status::ready);
    EXPECT_NO_THROW(closed.get());
    EXPECT_EQ(close_frames.load(), 1);
}

TEST(AutomationSessionLifecycle, ThreadedAdapterCancelsBeforeWireSubscription) {
    net::io_context fixture_io;
    tcp::acceptor acceptor(fixture_io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    std::atomic<int> close_frames{0};
    auto closed =
        net::co_spawn(fixture_io, serve_bidi_connection(acceptor, close_frames),
                      net::use_future_t<>{});
    std::jthread fixture_thread([&] { fixture_io.run_for(10s); });

    auto threading = std::make_shared<core::ThreadingContext>(1, 1);
    auto client = std::make_shared<core::ThreadedBiDiSession>(threading);
    auto connected = client->async_connect(
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()));
    ASSERT_EQ(connected.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(connected.get());

    std::promise<void> ready;
    auto paused = ready.get_future();
    std::promise<void> resume;
    auto unpaused = resume.get_future();
    threading->post_io(
        [ready = std::move(ready), unpaused = std::move(unpaused)]() mutable {
            ready.set_value();
            EXPECT_EQ(unpaused.wait_for(5s), std::future_status::ready);
        });
    EXPECT_EQ(paused.wait_for(5s), std::future_status::ready);
    auto subscription = client->subscribe("log.entryAdded", std::nullopt,
                                          [](const auto &, const auto &) {});
    subscription.cancel();
    resume.set_value();

    EXPECT_TRUE(client->send_command_await("test.echo", {}, 1s).empty());
    EXPECT_EQ(client->send_command_await("test.subscriptionCount", {}, 1s)
                  .at("count"),
              0);
    client->disconnect();
    ASSERT_EQ(closed.wait_for(5s), std::future_status::ready);
    EXPECT_NO_THROW(closed.get());
    EXPECT_EQ(close_frames.load(), 1);
}

} // namespace
} // namespace bidi
