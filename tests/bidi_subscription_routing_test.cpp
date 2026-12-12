import webdriverclient.bidi.core;

#include <gtest/gtest.h>

#include <algorithm>
#include <array>

namespace bidi::core {
namespace {

struct WireCall {
    std::string method;
    boost::json::object params;
};

TEST(BidiSubscriptionRouting,
     ShutdownReleasesSubscriptionConfirmedAfterItStarts) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    using Complete =
        std::function<void(bool, const boost::json::object &,
                           const std::string &, const std::string &)>;
    Complete acknowledge;
    std::vector<WireCall> calls;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, Complete complete) {
            calls.push_back({method, params});
            if (method == "session.subscribe") {
                acknowledge = std::move(complete);
            } else {
                EXPECT_EQ(method, "session.unsubscribe");
                complete(true, {}, "", "");
            }
        });

    int completions = 0;
    session->subscribe_event("log.entryAdded", [](ParsedEvent) {})
        .finally([&](auto handle, auto, auto) {
            EXPECT_FALSE(handle);
            ++completions;
        });
    io.poll();
    ASSERT_TRUE(acknowledge);

    int shutdowns = 0;
    const auto on_shutdown = [&](boost::system::error_code error) {
        EXPECT_FALSE(error);
        ++shutdowns;
    };
    session->async_disconnect(on_shutdown);
    session->async_disconnect(on_shutdown);
    session->send_command("test.newCommand", {}, [](ParsedResponse result) {
        EXPECT_EQ(result.error_code_raw, "shutdown");
    });
    io.poll();
    EXPECT_EQ(shutdowns, 0);

    acknowledge(true, {{"subscription", "late-id"}}, "", "");
    io.restart();
    io.run();
    EXPECT_EQ(completions, 1);
    EXPECT_EQ(shutdowns, 2);
    ASSERT_EQ(calls.size(), 2U);
    EXPECT_EQ(calls.back().params.at("subscriptions"),
              boost::json::array{"late-id"});
}

TEST(BidiSubscriptionRouting,
     MissingConfirmationDoesNotDelayShutdownIndefinitely) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    session->set_transport_sender(
        [](const std::string &method, const boost::json::object &,
           std::chrono::milliseconds,
           auto) { EXPECT_EQ(method, "session.subscribe"); });
    int completions = 0;
    session->send_command("session.subscribe",
                          {{"events", boost::json::array{"log.entryAdded"}}},
                          [&](ParsedResponse response) {
                              EXPECT_EQ(response.error_code_raw, "shutdown");
                              ++completions;
                          });
    io.poll();
    ASSERT_EQ(session->test_pending_size(), 1U);

    std::optional<boost::system::error_code> closed;
    session->async_disconnect(
        [&](boost::system::error_code error) { closed = error; });
    io.run_for(std::chrono::seconds(5));
    EXPECT_EQ(closed, net::error::timed_out);
    EXPECT_EQ(completions, 1);
    EXPECT_EQ(session->test_pending_size(), 0U);
}

TEST(BidiSubscriptionRouting, RoutesExistingAndNewFramesToTheirTopLevelScope) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    session->set_transport_sender([&](const std::string &method,
                                      const boost::json::object &params,
                                      std::chrono::milliseconds,
                                      auto complete) {
        if (method == "browsingContext.getTree") {
            complete(
                true,
                boost::json::parse(
                    R"({"contexts":[{"context":"tab-a","parent":null,"children":[{"context":"existing-frame","children":null}]},{"context":"tab-b","parent":null,"children":null}]})")
                    .as_object(),
                "", "");
        } else if (method == "session.subscribe") {
            const auto id =
                params.contains("contexts")
                    ? std::string(params.at("contexts").at(0).as_string())
                    : "topology";
            complete(true, {{"subscription", id}}, "", "");
        } else {
            EXPECT_EQ(method, "session.unsubscribe");
            complete(true, {}, "", "");
        }
    });

    int first = 0;
    int second = 0;
    auto a = session->subscribe_event_scoped("log.entryAdded", {"tab-a"},
                                             [&](ParsedEvent) { ++first; });
    auto b = session->subscribe_event_scoped("log.entryAdded", {"tab-b"},
                                             [&](ParsedEvent) { ++second; });
    io.run();
    io.restart();
    net::post(session->get_executor(), [&] {
        session->test_inject_message(
            R"({"type":"event","method":"log.entryAdded","params":{"source":{"context":"existing-frame"}}})");
        session->test_inject_message(
            R"({"type":"event","method":"browsingContext.contextCreated","params":{"context":"new-frame","parent":"tab-b"}})");
        session->test_inject_message(
            R"({"type":"event","method":"log.entryAdded","params":{"source":{"context":"new-frame"}}})");
        session->test_inject_message(
            R"({"type":"event","method":"browsingContext.contextDestroyed","params":{"context":"tab-b","parent":null}})");
        session->test_inject_message(
            R"({"type":"event","method":"log.entryAdded","params":{"source":{"context":"new-frame"}}})");
    });
    io.run();
    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 1);
    session->disconnect();
    io.restart();
    io.run();
}

TEST(BidiSubscriptionRouting, ScopesShareConfirmationAndReleaseById) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    std::vector<WireCall> calls;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, auto complete) {
            calls.push_back({method, params});
            boost::json::object result;
            if (method == "session.subscribe") {
                result["subscription"] = "sub-" + std::to_string(calls.size());
            } else if (method == "browsingContext.getTree") {
                result["contexts"] = boost::json::array{};
            }
            complete(true, result, "", "");
        });

    int first_events = 0;
    int second_events = 0;
    int third_events = 0;
    auto first = session->subscribe_event_scoped(
        "log.entryAdded", {"b", "a"}, [&](ParsedEvent) { ++first_events; });
    auto second =
        session->subscribe_event_scoped("log.entryAdded", {"a", "b", "a"},
                                        [&](ParsedEvent) { ++second_events; });
    auto third = session->subscribe_event_scoped(
        "log.entryAdded", {"c"}, [&](ParsedEvent) { ++third_events; });

    net::post(session->get_executor(), [&] {
        session->test_inject_message(
            R"({"type":"event","method":"log.entryAdded","params":{"source":{"context":"b"}}})");
    });
    ioc.run();
    ASSERT_EQ(calls.size(), 4U);
    EXPECT_EQ(first_events, 0);
    EXPECT_EQ(second_events, 0);
    EXPECT_EQ(third_events, 0);
    EXPECT_EQ(calls[2].params.at("contexts"), (boost::json::array{"a", "b"}));

    ioc.restart();
    net::post(session->get_executor(), [&] {
        session->test_inject_message(
            R"({"type":"event","method":"log.entryAdded","params":{"source":{"context":"b"}}})");
        session->test_inject_message(
            R"({"type":"event","method":"log.entryAdded","params":{"source":{"context":"c"}}})");
        first.cancel();
    });
    ioc.run();
    EXPECT_EQ(first_events, 1);
    EXPECT_EQ(second_events, 1);
    EXPECT_EQ(third_events, 1);
    EXPECT_EQ(calls.size(), 4U);

    ioc.restart();
    second.cancel();
    int closed = 0;
    auto on_close = [&](boost::system::error_code ec) {
        EXPECT_FALSE(ec) << ec.message();
        ++closed;
    };
    session->async_disconnect(on_close);
    session->async_disconnect(on_close);
    ioc.run();
    EXPECT_EQ(closed, 2);
    ASSERT_EQ(calls.size(), 6U);
    EXPECT_EQ(calls[4].method, "session.unsubscribe");
    EXPECT_EQ(calls[4].params.at("subscriptions"), boost::json::array{"sub-3"});
    EXPECT_EQ(calls[5].method, "session.unsubscribe");
    auto ids = boost::json::value_to<std::vector<std::string>>(
        calls[5].params.at("subscriptions"));
    std::ranges::sort(ids);
    EXPECT_EQ(ids, (std::vector<std::string>{"sub-1", "sub-4"}));
}

TEST(BidiSubscriptionRouting, ConcurrentGlobalSubscribersWaitForConfirmation) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    std::vector<WireCall> calls;
    using Completion =
        std::function<void(bool, const boost::json::object &,
                           const std::string &, const std::string &)>;
    Completion confirm;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, Completion complete) {
            calls.push_back({method, params});
            if (method == "session.subscribe") {
                confirm = std::move(complete);
            } else {
                complete(true, {}, "", "");
            }
        });

    auto cancelled =
        session->subscribe_event("log.entryAdded", [](ParsedEvent) {
            ADD_FAILURE() << "Cancelled global listener received an event";
        });
    int cancellations = 0;
    cancelled.finally([&](auto handle, auto error, std::exception_ptr failure) {
        EXPECT_FALSE(handle);
        EXPECT_EQ(error, net::error::operation_aborted);
        EXPECT_FALSE(failure);
        ++cancellations;
    });
    int delivered = 0;
    int confirmations = 0;
    std::vector<std::shared_ptr<BiDiSession::Subscription>> handles;
    for (int listener = 0; listener < 2; ++listener) {
        session
            ->subscribe_event("log.entryAdded",
                              [&](ParsedEvent) { ++delivered; })
            .finally([&](auto handle, auto error,
                         std::exception_ptr exception) {
                EXPECT_FALSE(error);
                EXPECT_FALSE(exception);
                ASSERT_TRUE(handle);
                ++confirmations;
                EXPECT_EQ((*handle)->subscription_id(), "global-subscription");
                handles.push_back(std::move(*handle));
            });
    }
    constexpr auto event =
        R"({"type":"event","method":"log.entryAdded","params":{}})";
    ioc.poll();
    ASSERT_EQ(calls.size(), 1U);
    ASSERT_TRUE(confirm);
    EXPECT_EQ(confirmations, 0);
    net::post(session->get_executor(),
              [&] { session->test_inject_message(event); });
    ioc.poll();
    EXPECT_EQ(delivered, 0);

    cancelled.request_stop();
    ioc.poll();
    EXPECT_EQ(cancellations, 1);
    EXPECT_EQ(confirmations, 0);
    EXPECT_EQ(calls.size(), 1U);
    EXPECT_EQ(session->test_pending_size(), 1U);

    confirm(true, boost::json::object{{"subscription", "global-subscription"}},
            "", "");
    ioc.run();
    EXPECT_EQ(confirmations, 2);
    EXPECT_EQ(cancellations, 1);
    ioc.restart();
    net::post(session->get_executor(),
              [&] { session->test_inject_message(event); });
    ioc.run();
    EXPECT_EQ(delivered, 2);

    ioc.restart();
    handles.clear();
    ioc.run();
    ASSERT_EQ(calls.size(), 2U);
    EXPECT_EQ(calls.back().method, "session.unsubscribe");
    EXPECT_EQ(calls.back().params.at("subscriptions"),
              boost::json::array{"global-subscription"});
}

TEST(BidiSubscriptionRouting, ManualGlobalUnsubscribePreservesOtherListeners) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    std::vector<WireCall> calls;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, auto complete) {
            calls.push_back({method, params});
            if (method == "session.subscribe") {
                complete(true, {{"subscription", "global-id"}}, "", "");
            } else {
                EXPECT_EQ(method, "session.unsubscribe");
                complete(true, {}, "", "");
            }
        });

    constexpr auto method = "log.entryAdded";
    constexpr auto event =
        R"({"type":"event","method":"log.entryAdded","params":{}})";
    std::vector<int> deliveries;
    auto local = session->subscribe_event_scoped(
        method, {}, [&](ParsedEvent) { deliveries.push_back(0); });
    std::array<std::shared_ptr<BiDiSession::Subscription>, 2> handles;
    for (std::size_t index = 0; index < handles.size(); ++index) {
        session
            ->subscribe_event(method,
                              [&, index](ParsedEvent) {
                                  deliveries.push_back(
                                      static_cast<int>(index + 1));
                              })
            .finally([&, index](auto handle, auto error,
                                std::exception_ptr failure) {
                EXPECT_FALSE(error);
                EXPECT_FALSE(failure);
                ASSERT_TRUE(handle);
                handles[index] = std::move(*handle);
            });
    }
    io.run();
    ASSERT_TRUE(handles[0]);
    ASSERT_TRUE(handles[1]);
    ASSERT_EQ(calls.size(), 1U);

    io.restart();
    session->unsubscribe_event(method);
    net::post(session->get_executor(),
              [&] { session->test_inject_message(event); });
    io.run();
    EXPECT_EQ(deliveries, (std::vector<int>{0, 1}));
    EXPECT_EQ(calls.size(), 1U);

    io.restart();
    handles[1]->cancel();
    io.run();
    EXPECT_EQ(calls.size(), 1U);

    io.restart();
    handles[0]->cancel();
    session->unsubscribe_event(method);
    net::post(session->get_executor(),
              [&] { session->test_inject_message(event); });
    io.run();
    EXPECT_EQ(deliveries, (std::vector<int>{0, 1, 0}));
    ASSERT_EQ(calls.size(), 2U);
    EXPECT_EQ(calls.back().method, "session.unsubscribe");
    EXPECT_EQ(calls.back().params.at("subscriptions"),
              boost::json::array{"global-id"});
}

TEST(BidiSubscriptionRouting, CancelledScopedConfirmationRollsBackById) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    using Complete =
        std::function<void(bool, const boost::json::object &,
                           const std::string &, const std::string &)>;
    Complete acknowledge;
    std::vector<boost::json::object> unsubscribes;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, Complete complete) {
            if (method == "browsingContext.getTree") {
                complete(true, {{"contexts", boost::json::array{}}}, "", "");
            } else if (method == "session.subscribe" &&
                       params.contains("contexts")) {
                acknowledge = std::move(complete);
            } else if (method == "session.subscribe") {
                complete(true, {{"subscription", "topology"}}, "", "");
            } else {
                EXPECT_EQ(method, "session.unsubscribe");
                unsubscribes.push_back(params);
                complete(true, {}, "", "");
            }
        });

    int events = 0;
    auto subscription = session->subscribe_event_scoped_async(
        "log.entryAdded", {"tab"}, [&](ParsedEvent) { ++events; });
    std::optional<asyncx::EC> error;
    int completions = 0;
    subscription.finally([&](auto handle, auto ec, std::exception_ptr failure) {
        EXPECT_FALSE(handle);
        EXPECT_FALSE(failure);
        error = ec;
        ++completions;
    });
    io.poll();
    ASSERT_TRUE(acknowledge);
    EXPECT_FALSE(error);

    subscription.request_stop();
    io.poll();
    EXPECT_EQ(error, net::error::operation_aborted);
    EXPECT_EQ(completions, 1);
    EXPECT_TRUE(unsubscribes.empty());
    EXPECT_EQ(session->test_pending_size(), 1U);

    acknowledge(true, {{"subscription", "scoped"}}, "", "");
    net::post(session->get_executor(), [&] {
        session->test_inject_message(
            R"({"type":"event","method":"log.entryAdded","params":{"source":{"context":"tab"}}})");
    });
    io.run();
    EXPECT_EQ(events, 0);
    EXPECT_EQ(completions, 1);
    ASSERT_EQ(unsubscribes.size(), 1U);
    EXPECT_EQ(unsubscribes.front().at("subscriptions"),
              boost::json::array{"scoped"});
}

} // namespace
} // namespace bidi::core
