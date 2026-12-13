import webdriverclient.bidi.core;
import webdriverclient.bidi.ids;

#include <gtest/gtest.h>

#include <array>
#include <thread>
#include <vector>

namespace bidi::core {
namespace {

using namespace std::chrono_literals;
using TransportCompletion =
    std::function<void(bool, const boost::json::object &, const std::string &,
                       const std::string &)>;

TEST(BidiSessionRouting, PendingResponsesReordered) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));

    std::vector<TransportCompletion> pending;
    std::vector<id_type> delivered;
    session->set_transport_sender(
        [&](const std::string &, const boost::json::object &,
            std::chrono::milliseconds, TransportCompletion completion) {
            pending.push_back(std::move(completion));
            if (pending.size() == 2U) {
                pending[1](true, {}, "", "");
                pending[0](true, {}, "", "");
                pending[0](true, {}, "", "");
            }
        });

    auto on_response = [&](ParsedResponse response) {
        EXPECT_TRUE(response.is_success);
        delivered.push_back(response.id);
    };
    session->send_command("cmd.one", {}, on_response);
    session->send_command("cmd.two", {}, on_response);

    std::jthread worker([&ioc] { ioc.run(); });
    ioc.run();
    worker.join();

    EXPECT_EQ(delivered, (std::vector<id_type>{2, 1}));
    EXPECT_EQ(session->test_pending_size(), 0U);
}

TEST(BidiSessionRouting, EventDispatchAndUnsubscribe) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));

    constexpr auto event =
        R"({"type":"event","method":"log.entryAdded","params":{}})";
    BiDiSession::Subscription subscription;
    int calls = 0;
    net::post(session->get_executor(), [&] {
        subscription = session->subscribe_event_scoped(
            std::string(bidi::ids::events::log_entryAdded), {},
            [&](ParsedEvent parsed) {
                EXPECT_EQ(parsed.method, bidi::ids::events::log_entryAdded);
                ++calls;
            });

        session->test_inject_message(event);
        subscription.cancel();
        net::post(session->get_executor(),
                  [&] { session->test_inject_message(event); });
    });

    ioc.run();
    EXPECT_EQ(calls, 1);
}

TEST(BidiSessionRouting, OnErrorClearsPendingBeforeCallback) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    session->set_transport_sender(
        [](const std::string &, const boost::json::object &,
           std::chrono::milliseconds, TransportCompletion) {});

    int errors = 0;
    session->send_command("cmd.err", {}, [&](ParsedResponse response) {
        EXPECT_FALSE(response.is_success);
        EXPECT_EQ(response.error_code_raw, "websocket_error");
        EXPECT_EQ(session->test_pending_size(), 0U);
        ++errors;
    });

    net::post(session->get_executor(), [&] {
        session->test_inject_error(net::error::connection_reset);
        session->test_inject_message(
            R"({"id":1,"type":"success","result":{}})");
    });
    ioc.run();
    EXPECT_EQ(errors, 1);
}

TEST(BidiSessionRouting, DisconnectCompletesDrainAndRejectsNewCommands) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    TransportCompletion late_reply;
    session->set_transport_sender(
        [&](const std::string &, const boost::json::object &,
            std::chrono::milliseconds, TransportCompletion completion) {
            late_reply = std::move(completion);
        });

    std::vector<std::string> outcomes;
    auto record = [&](ParsedResponse response) {
        EXPECT_FALSE(response.is_success);
        outcomes.push_back(std::move(response.error_code_raw));
    };
    session->send_command("cmd.pending", {}, record, 30s);
    bool drain_done = false;
    net::co_spawn(ioc, session->await_pending_operations_complete(30s),
                  [&](std::exception_ptr error) {
                      EXPECT_FALSE(error);
                      EXPECT_EQ(session->test_pending_size(), 0U);
                      drain_done = true;
                  });

    int closes = 0;
    net::post(session->get_executor(), [&] {
        session->async_disconnect([&](boost::system::error_code ec) {
            EXPECT_FALSE(ec) << ec.message();
            ++closes;
            ASSERT_TRUE(late_reply);
            late_reply(true, {}, "", "");
        });
        session->send_command("cmd.late", {}, record);
    });

    ioc.run_for(2s);
    EXPECT_TRUE(ioc.stopped());
    EXPECT_TRUE(drain_done);
    EXPECT_EQ(closes, 1);
    EXPECT_EQ(outcomes, (std::vector<std::string>{"shutdown", "shutdown"}));
}

TEST(BidiSessionRouting, DisconnectCompletesWhenUnsubscribeFailsInline) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    session->set_transport_sender(
        [](const std::string &method, const boost::json::object &,
           std::chrono::milliseconds, TransportCompletion complete) {
            EXPECT_EQ(method, "session.subscribe");
            complete(true, {{"subscription", "remote-subscription"}}, "", "");
        });

    int completions = 0;
    session->send_command(
        "session.subscribe", {{"events", boost::json::array{"log.entryAdded"}}},
        [&](ParsedResponse response) {
            EXPECT_TRUE(response.is_success);
            session->set_transport_sender({});
            session->async_disconnect([&](boost::system::error_code ec) {
                EXPECT_EQ(ec, make_error_code(boost::system::errc::io_error));
                ++completions;
            });
        });

    ioc.run_for(500ms);
    EXPECT_TRUE(ioc.stopped());
    EXPECT_EQ(completions, 1);
}

TEST(BidiSessionRouting, TimeoutWinsOverLateReply) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    TransportCompletion late_reply;
    session->set_transport_sender(
        [&](const std::string &, const boost::json::object &,
            std::chrono::milliseconds, TransportCompletion completion) {
            late_reply = std::move(completion);
        });

    int completions = 0;
    session->send_command(
        "cmd.timeout", {},
        [&](ParsedResponse response) {
            EXPECT_TRUE(response.timeout_expired);
            EXPECT_EQ(session->test_pending_size(), 0U);
            ++completions;
            ASSERT_TRUE(late_reply);
            late_reply(true, {}, "", "");
        },
        1ms);

    ioc.run_for(2s);
    EXPECT_TRUE(ioc.stopped());
    EXPECT_EQ(completions, 1);
}

TEST(BidiSessionRouting, ExpiredDeadlineWinsBeforeTimerHandlerRuns) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    int replies = 0;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &,
            std::chrono::milliseconds, TransportCompletion reply) {
            ++replies;
            session->test_inject_message(
                R"({"id":1,"type":"success","result":{"late":true}})");
            EXPECT_EQ(method, "cmd.expired");
            reply(true, {{"late", true}}, "", "");
        });

    int completions = 0;
    session->send_command(
        "cmd.expired", {},
        [&](ParsedResponse response) {
            EXPECT_EQ(response.id, 1U);
            EXPECT_FALSE(response.is_success);
            EXPECT_TRUE(response.timeout_expired);
            EXPECT_EQ(response.error_code_raw, "timeout");
            EXPECT_TRUE(response.result.empty());
            EXPECT_EQ(session->test_pending_size(), 0U);
            ++completions;
        },
        0ms);

    std::jthread worker([&ioc] { ioc.run(); });
    ioc.run();
    worker.join();
    EXPECT_EQ(replies, 1);
    EXPECT_EQ(completions, 1);
}

TEST(BidiSessionRouting, ThrowingTransportCompletesRequestAndCancelsItsTimer) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    session->set_transport_sender(
        [](const std::string &method, const boost::json::object &,
           std::chrono::milliseconds, TransportCompletion reply) {
            if (method == "cmd.throw") {
                throw std::runtime_error("fixture send failed");
            }
            reply(true, {}, "", "");
        });

    std::vector<std::string> completions;
    session->send_command(
        "cmd.throw", {},
        [&](ParsedResponse response) {
            EXPECT_FALSE(response.is_success);
            EXPECT_FALSE(response.timeout_expired);
            EXPECT_EQ(response.error_code_raw, "transport");
            EXPECT_EQ(response.error_message, "fixture send failed");
            EXPECT_EQ(session->test_pending_size(), 0U);
            completions.push_back(std::move(response.method));
            session->send_command("cmd.after", {}, [&](ParsedResponse next) {
                EXPECT_TRUE(next.is_success);
                completions.push_back(std::move(next.method));
            });
        },
        30s);
    EXPECT_NO_THROW(ioc.run_for(2s));
    EXPECT_TRUE(ioc.stopped());
    EXPECT_EQ(session->test_pending_size(), 0U);
    EXPECT_EQ(completions,
              (std::vector<std::string>{"cmd.throw", "cmd.after"}));
}

TEST(BidiSessionRouting, CancellationBeforeSendAndAfterDispatchCompletesOnce) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    std::stop_source before_send;
    std::stop_source after_send;
    before_send.request_stop();
    int sends = 0;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &,
            std::chrono::milliseconds, TransportCompletion completion) {
            EXPECT_EQ(method, "cmd.after");
            ++sends;
            after_send.request_stop();
            completion(true, {}, "", "");
        });

    int completions = 0;
    auto cancelled = [&](ParsedResponse response) {
        EXPECT_EQ(response.error_code_raw, "cancelled");
        ++completions;
    };
    session->send_command("cmd.before", {}, cancelled, 30s,
                          std::source_location::current(),
                          before_send.get_token());
    session->send_command("cmd.after", {}, cancelled, 30s,
                          std::source_location::current(),
                          after_send.get_token());

    ioc.run_for(2s);
    EXPECT_TRUE(ioc.stopped());
    EXPECT_EQ(sends, 1);
    EXPECT_EQ(completions, 2);
    EXPECT_EQ(session->test_pending_size(), 0U);
}

TEST(BidiSessionRouting, MalformedCorrelatedResponseCompletesRequest) {
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    session->set_transport_sender(
        [](const std::string &, const boost::json::object &,
           std::chrono::milliseconds, TransportCompletion) {});

    int completions = 0;
    session->send_command(
        "cmd.malformed", {},
        [&](ParsedResponse response) {
            EXPECT_FALSE(response.is_success);
            EXPECT_EQ(response.error_code_raw, "protocol_error");
            EXPECT_EQ(response.id, 1U);
            ++completions;
        },
        30s);
    net::post(session->get_executor(), [&] {
        session->test_inject_message(
            R"({"type":"error","id":null,"error":"unknown error","message":"uncorrelated"})");
        session->test_inject_message(
            R"({"id":1,"type":"success","result":null})");
        session->test_inject_message(
            R"({"id":1,"type":"success","result":{}})");
    });

    ioc.run_for(2s);
    EXPECT_TRUE(ioc.stopped());
    EXPECT_EQ(completions, 1);
}

TEST(BidiSessionRouting, InvalidInboundCommandEnvelopeCompletesItsRequest) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    session->set_transport_sender(
        [](const std::string &, const boost::json::object &,
           std::chrono::milliseconds, TransportCompletion) {});

    constexpr auto payload =
        R"({"id":1,"method":"test.echo","params":{},"result":{}})";
    int completions = 0;
    session->send_command("test.echo", {}, [&](ParsedResponse response) {
        EXPECT_FALSE(response.is_success);
        EXPECT_EQ(response.error_code_raw, "protocol_error");
        EXPECT_EQ(response.raw_json, payload);
        EXPECT_EQ(response.method, "test.echo");
        EXPECT_EQ(session->test_pending_size(), 0U);
        ++completions;
    });
    net::post(session->get_executor(), [&] {
        session->test_inject_message(payload);
        session->test_inject_message(
            R"({"id":1,"type":"success","result":{}})");
    });

    io.run();
    EXPECT_EQ(completions, 1);
}

} // namespace
} // namespace bidi::core
