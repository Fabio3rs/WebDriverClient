// Testes de conformidade com a especificação WebDriver BiDi
// Verificam envelopes de comando, resposta de sucesso, resposta de erro e
// evento. Se algum comportamento observado divergir da spec, o teste falha
// explicitamente para forçar correção no código de produção.

import webdriverclient.bidi.client;
import webdriverclient.bidi.core;
import webdriverclient.bidi.script.extraction;
import webdriverclient.bidi.script.function_wrapper;
import webdriverclient.bidi.ids;
#include <boost/describe/class.hpp>
import webdriverclient.deps.boost;
#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <span>
#include <tuple>

using namespace bidi::core;

namespace {

struct ScriptViewResult {
    std::string_view text;
};
BOOST_DESCRIBE_STRUCT(ScriptViewResult, (), (text))

struct ScriptOwnedResult {
    std::string text;
};
BOOST_DESCRIBE_STRUCT(ScriptOwnedResult, (), (text))

// Helper para construir JSON bruto simples sem depender de serializer aqui.
auto make_success_response(id_type id, const boost::json::object &result = {})
    -> std::string {
    boost::json::object o;
    o["id"] = static_cast<std::int64_t>(id);
    o["type"] = "success";
    o["result"] = result;
    auto s = boost::json::serialize(o);
    return s;
}

auto make_error_response(id_type id,
                         const std::string &code = "invalid argument",
                         const std::string &msg = "bad") -> std::string {
    boost::json::object o;
    o["id"] = static_cast<std::int64_t>(id);
    o["type"] = "error";
    o["error"] = code;
    o["message"] = msg;
    return boost::json::serialize(o);
}

auto make_event(const std::string &method,
                const boost::json::object &params = {}) -> std::string {
    boost::json::object o;
    o["type"] = "event";
    o["method"] = method;
    o["params"] = params;
    return boost::json::serialize(o);
}

} // namespace

TEST(BidiClientSpec, ParseSuccessResponseAccordingToSpec) {
    boost::json::object result{{"value", 123}};
    auto payload = make_success_response(42, result);
    auto resp = parse_response(payload);
    ASSERT_TRUE(resp.has_value()) << "Resposta válida deve ser parseada";
    EXPECT_EQ(resp->id, 42U);
    EXPECT_TRUE(resp->is_success) << "type=success deve marcar is_success=true";
    ASSERT_TRUE(resp->result.contains("value"));
    EXPECT_EQ(resp->result["value"].as_int64(), 123);
    EXPECT_TRUE(resp->error_code_raw.empty());
}

TEST(BidiClientSpec, ParseErrorResponseAccordingToSpec) {
    auto payload = make_error_response(7, "no such node", "not found");
    auto resp = parse_response(payload);
    ASSERT_TRUE(resp.has_value());
    EXPECT_EQ(resp->id, 7U);
    EXPECT_FALSE(resp->is_success) << "type=error deve marcar is_success=false";
    EXPECT_EQ(resp->error_code_raw, "no such node");
    EXPECT_EQ(resp->error_message, "not found");
}

TEST(BidiClientSpec, ParseEventAccordingToSpec) {
    boost::json::object evp{{"text", "hi"}};
    auto payload =
        make_event(std::string(bidi::ids::events::log_entryAdded), evp);
    auto evt = parse_event(payload);
    ASSERT_TRUE(evt.has_value());
    EXPECT_EQ(evt->method, bidi::ids::events::log_entryAdded);
    ASSERT_TRUE(evt->params.contains("text"));
    EXPECT_EQ(evt->params["text"].as_string(), "hi");
}

TEST(BidiClientSpec, RejectResponseMissingTypeIsOffSpec) {
    // Off-spec: resposta deve ter campo type=success|error
    std::string bad = R"({"id":1,"result":{}})"; // falta "type"
    auto resp = parse_response(bad);
    EXPECT_FALSE(resp.has_value())
        << "Resposta sem type deve ser rejeitada (spec exige type)";
}

TEST(BidiClientSpec, RejectEventMissingTypeIsOffSpec) {
    // Off-spec: evento deve ter type=event
    std::string bad = R"({"method":"log.entryAdded","params":{}})";
    auto evt = parse_event(bad);
    EXPECT_FALSE(evt.has_value()) << "Evento sem type=event deve ser rejeitado";
}

TEST(BidiClientSpec, DetectMessageKindFastPath) {
    EXPECT_EQ(detect_message_kind(R"({"id":2,"method":"x","params":{}})"),
              MessageKind::Command);
    EXPECT_EQ(detect_message_kind(make_success_response(2)),
              MessageKind::Response);
    EXPECT_EQ(detect_message_kind(make_event("log.entryAdded")),
              MessageKind::Event);
    EXPECT_EQ(detect_message_kind(R"({"foo":1})"), MessageKind::Unknown);
}

TEST(BidiClientSpec, ScriptArgumentsEncodeNestedJsonAsLocalValues) {
    const auto object = boost::json::parse(R"({"items":[1,null]})");
    const boost::json::object raw{{"handle", "fixture-handle"}};
    const auto args =
        bidi::script::make_args_array(std::vector<int>{1, 2}, object, raw);
    EXPECT_EQ(args, boost::json::parse(R"([
        {"type":"array","value":[{"type":"number","value":1},{"type":"number","value":2}]},
        {"type":"object","value":[["items",{"type":"array","value":[{"type":"number","value":1},{"type":"null"}]}]]},
        {"handle":"fixture-handle"}
    ])")
                        .as_array());
}

TEST(BidiClientSpec, ScriptArgumentsEncodeSpecialNumbersAsProtocolStrings) {
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto infinity = std::numeric_limits<double>::infinity();
    const auto args = bidi::script::make_args_array(
        nan, infinity, -infinity, -0.0, 0.0,
        boost::json::value(boost::json::array{nan, -0.0}));
    EXPECT_EQ(args, boost::json::parse(R"([
        {"type":"number","value":"NaN"},
        {"type":"number","value":"Infinity"},
        {"type":"number","value":"-Infinity"},
        {"type":"number","value":"-0"},
        {"type":"number","value":0.0},
        {"type":"array","value":[{"type":"number","value":"NaN"},{"type":"number","value":"-0"}]}
    ])")
                        .as_array());
}

TEST(BidiClientSpec, ScriptResultsDecodeSpecialNumbersAndUndefined) {
    const auto nested = boost::json::parse(R"({"type":"success",
        "result":{"type":"array","value":[
            {"type":"number","value":"NaN"},
            {"type":"number","value":"Infinity"},
            {"type":"number","value":"-Infinity"},
            {"type":"number","value":"-0"},
            {"type":"undefined"},
            {"type":"null"}
        ]}
    })")
                            .as_object();
    const auto values =
        bidi::script::extract_value<std::vector<std::optional<double>>>(nested);
    ASSERT_EQ(values.size(), 6U);
    ASSERT_TRUE(values[0]);
    EXPECT_TRUE(std::isnan(*values[0]));
    EXPECT_EQ(values[1], std::numeric_limits<double>::infinity());
    EXPECT_EQ(values[2], -std::numeric_limits<double>::infinity());
    ASSERT_TRUE(values[3]);
    EXPECT_EQ(*values[3], 0.0);
    EXPECT_TRUE(std::signbit(*values[3]));
    EXPECT_FALSE(values[4]);
    EXPECT_FALSE(values[5]);

    const auto malformed =
        boost::json::parse(
            R"({"type":"success","result":{"type":"number","value":"123"}})")
            .as_object();
    EXPECT_THROW((void)bidi::script::extract_value<std::string>(malformed),
                 std::runtime_error);
}

TEST(BidiClientSpec, ScriptResultsDecodeNestedRemoteValues) {
    const auto result = boost::json::parse(R"({"type":"success",
        "result":{"type":"object","value":[
            ["items",{"type":"array","value":[{"type":"number","value":1},{"type":"null"}]}],
            [{"type":"string","value":"ready"},{"type":"boolean","value":true}]
        ]}
    })")
                            .as_object();
    EXPECT_EQ(
        bidi::script::extract_value<boost::json::object>(result),
        boost::json::parse(R"({"items":[1,null],"ready":true})").as_object());

    const boost::json::object null_result{
        {"type", "success"}, {"result", boost::json::object{{"type", "null"}}}};
    EXPECT_TRUE(bidi::script::has_value(null_result));
    EXPECT_TRUE(
        bidi::script::extract_value<boost::json::value>(null_result).is_null());

    const auto truncated = boost::json::parse(R"({"type":"success",
        "result":{"type":"array","value":[{"type":"object","handle":"handle"}]}
    })")
                               .as_object();
    EXPECT_THROW(
        static_cast<void>(
            bidi::script::extract_value<boost::json::array>(truncated)),
        std::runtime_error);
}

TEST(BidiClientSpec, ExtractedScriptResultOwnsItsJsonStorage) {
    boost::json::monotonic_resource arena;
    const auto envelope = boost::json::parse(
        R"({"type":"success","result":{"type":"string","value":"text stored in the incoming message arena"}})",
        boost::json::storage_ptr(&arena));
    const auto result =
        bidi::script::extract_value<boost::json::value>(envelope.as_object());
    EXPECT_EQ(result, "text stored in the incoming message arena");
    EXPECT_NE(result.storage().get(), &arena);
}

TEST(BidiClientSpec, ScriptResultsRejectBorrowedContainerElements) {
    const auto result = boost::json::parse(R"({"type":"success",
        "result":{"type":"array","value":[{"type":"string","value":"fixture text"}]}
    })")
                            .as_object();
    using StringViews = std::vector<std::string_view>;
    using TupleWithView = std::tuple<boost::json::string_view>;
    using OptionalStringViews = std::optional<StringViews>;
    using Spans = std::vector<std::span<const char>>;
    EXPECT_THROW((void)bidi::script::extract_value<StringViews>(result),
                 std::runtime_error);
    EXPECT_THROW((void)bidi::script::extract_value<TupleWithView>(result),
                 std::runtime_error);
    EXPECT_THROW((void)bidi::script::extract_value<OptionalStringViews>(result),
                 std::runtime_error);
    EXPECT_THROW((void)bidi::script::extract_value<Spans>(result),
                 std::runtime_error);
    EXPECT_EQ(bidi::script::extract_value<std::vector<std::string>>(result),
              std::vector<std::string>{"fixture text"});
}

TEST(BidiClientSpec, ScriptResultsRejectBorrowedMapKeysAndDescribedMembers) {
    const auto result = boost::json::parse(R"({"type":"success",
        "result":{"type":"object","value":[["text",{"type":"string","value":"fixture text"}]]}
    })")
                            .as_object();
    using MapWithViewKeys = std::map<std::string_view, std::string>;
    using MapWithViewValues = std::map<std::string, std::string_view>;
    using OwningMap = std::map<std::string, std::string>;
    EXPECT_THROW((void)bidi::script::extract_value<MapWithViewKeys>(result),
                 std::runtime_error);
    EXPECT_THROW((void)bidi::script::extract_value<MapWithViewValues>(result),
                 std::runtime_error);
    EXPECT_THROW((void)bidi::script::extract_value<ScriptViewResult>(result),
                 std::runtime_error);
    EXPECT_EQ(bidi::script::extract_value<OwningMap>(result),
              (OwningMap{{"text", "fixture text"}}));
}

TEST(BidiClientSpec, DescribedScriptResultSurvivesTheInputArena) {
    const auto owned = [] {
        boost::json::monotonic_resource arena;
        const auto envelope = boost::json::parse(
            R"({"type":"success","result":{"type":"object","value":[["text",{"type":"string","value":"text stored in the incoming message arena"}]]}})",
            boost::json::storage_ptr(&arena));
        return bidi::script::extract_value<ScriptOwnedResult>(
            envelope.as_object());
    }();
    EXPECT_EQ(owned.text, "text stored in the incoming message arena");
}

TEST(BidiClientSpec, PolicyAwareScriptFailuresIdentifyTheirCommand) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    bidi::Client client(session);
    session->set_transport_sender([](const std::string &,
                                     const boost::json::object &,
                                     std::chrono::milliseconds, auto complete) {
        complete(false, {}, "invalid argument", "fixture protocol failure");
    });
    constexpr auto policy = bidi::script::script_eval_policy::return_outcome;
    auto evaluate = client.evaluate("42", "context", policy);
    auto call_function =
        client.call_function("() => 42", "context", {}, policy);
    auto evaluation = net::co_spawn(io, evaluate(), net::use_future_t<>{});
    auto call = net::co_spawn(io, call_function(), net::use_future_t<>{});
    io.run();

    const auto expect_failure = [](auto &future, std::string_view method) {
        try {
            static_cast<void>(future.get());
            ADD_FAILURE() << "Expected a BiDi command error";
        } catch (const std::runtime_error &error) {
            const std::string_view message = error.what();
            EXPECT_TRUE(message.starts_with(method)) << message;
            EXPECT_NE(message.find("invalid argument"), std::string_view::npos);
            EXPECT_NE(message.find("fixture protocol failure"),
                      std::string_view::npos);
        }
    };
    expect_failure(evaluation, "script.evaluate failed");
    expect_failure(call, "script.callFunction failed");
}

TEST(BidiClientSpec, FunctionCallOwnsItsDiagnosticDeclaration) {
    boost::asio::io_context io;
    auto session = std::make_shared<bidi::core::BiDiSession>(
        std::make_shared<bidi::core::WebSocketClient>(io));
    auto client = std::make_shared<bidi::Client>(session);
    constexpr std::string_view declaration =
        "function original() { return {}; }";
    constexpr std::string_view replacement = "function replacement() {}";
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, auto complete) {
            EXPECT_EQ(method, "script.callFunction");
            EXPECT_EQ(std::string(params.at("functionDeclaration").as_string()),
                      declaration);
            complete(true,
                     {{"type", "success"},
                      {"realm", "fixture-realm"},
                      {"result", boost::json::object{{"type", "object"}}}},
                     "", "");
        });

    auto caller = bidi::script::make_function_caller<int>(
        client, "fixture-context", std::string(declaration));
    auto operation = caller();
    caller.function_declaration = replacement;
    auto result =
        boost::asio::co_spawn(io, operation(), boost::asio::use_future_t<>{});
    auto detached = bidi::script::make_function_caller<int>(
        client, "fixture-context", std::string(declaration))();
    auto detached_result =
        boost::asio::co_spawn(io, detached(), boost::asio::use_future_t<>{});
    io.run();

    auto expect_original_declaration = [&](std::future<int> &pending) {
        try {
            static_cast<void>(pending.get());
            ADD_FAILURE() << "Expected the missing value to fail conversion";
        } catch (const std::runtime_error &error) {
            const std::string_view message = error.what();
            EXPECT_NE(message.find(declaration), std::string_view::npos);
            EXPECT_EQ(message.find(replacement), std::string_view::npos);
        }
    };
    expect_original_declaration(result);
    expect_original_declaration(detached_result);
}

TEST(BidiClientSpec, ComposedCommandStartsOnlyWhenObservedAndOwnsItsInputs) {
    boost::asio::io_context io;
    auto transport = std::make_shared<bidi::core::WebSocketClient>(io);
    auto session = std::make_shared<bidi::core::BiDiSession>(transport);
    auto client = std::make_shared<bidi::Client>(session);
    int sends = 0;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, auto complete) {
            ++sends;
            EXPECT_EQ(method, "browsingContext.navigate");
            EXPECT_EQ(params.at("context"), "temporary-context");
            EXPECT_EQ(params.at("url"), "about:blank");
            complete(true, {}, "", "");
        });

    auto operation = client
                         ->navigate(std::string("temporary-context"),
                                    std::string("about:blank"))
                         .map([](const std::string &url) { return url; });
    io.poll();
    EXPECT_EQ(sends, 0);

    auto result = operation.as_boost_future();
    io.restart();
    io.run();
    EXPECT_EQ(result.get(), "about:blank");
    EXPECT_EQ(sends, 1);
}

TEST(BidiClientSpec, LazyTokenOwnsArenaBackedCommandParameters) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    auto client = std::make_shared<bidi::Client>(session);
    int sends = 0;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, auto complete) {
            ++sends;
            EXPECT_EQ(method, "test.echo");
            complete(true, params, "", "");
        });

    auto operation = [&] {
        boost::json::monotonic_resource arena;
        boost::json::object params{boost::json::storage_ptr{&arena}};
        params["nested"] = boost::json::array{"arena payload"};
        return client->async_send(std::string{"test.echo"}, std::move(params),
                                  net::use_awaitable_t<>{});
    }();
    io.poll();
    EXPECT_EQ(sends, 0);
    io.restart();

    std::exception_ptr error;
    boost::json::object response;
    net::co_spawn(io, std::move(operation),
                  [&](std::exception_ptr failure, boost::json::object result) {
                      error = failure;
                      response = std::move(result);
                  });
    io.run();
    EXPECT_FALSE(error);
    EXPECT_EQ(sends, 1);
    EXPECT_EQ(response, (boost::json::object{
                            {"nested", boost::json::array{"arena payload"}}}));
}

TEST(BidiClientSpec, AsyncSendDistinguishesProtocolAndRemoteErrors) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    bidi::Client client(session);
    session->set_transport_sender([](const std::string &method,
                                     const boost::json::object &,
                                     std::chrono::milliseconds, auto complete) {
        if (method == "test.timeout") {
            complete(false, {}, "timeout", "fixture timeout");
        }
    });

    int completions = 0;
    const auto expect_error = [&](boost::system::error_code expected) {
        return [&, expected](boost::system::error_code error,
                             boost::json::object) {
            EXPECT_EQ(error, expected);
            ++completions;
        };
    };

    using boost::system::errc::make_error_code;
    client.async_send(
        "test.invalidEnvelope", {},
        expect_error(make_error_code(boost::system::errc::protocol_error)));
    client.async_send(
        "test.remoteFailure", {},
        expect_error(make_error_code(boost::system::errc::io_error)));
    net::cancellation_signal cancel;
    client.async_send(
        "test.cancel", {},
        net::bind_cancellation_slot(
            cancel.slot(), expect_error(net::error::operation_aborted)));
    client.async_send("test.timeout", {}, expect_error(net::error::timed_out));
    net::post(session->get_executor(), [&] {
        session->test_inject_message(
            R"({"id":1,"type":"success","result":[]})");
        session->test_inject_message(
            R"({"id":2,"type":"error","error":"invalid argument","message":"fixture rejection"})");
        cancel.emit(net::cancellation_type::terminal);
    });

    io.run();
    EXPECT_EQ(completions, 4);
}

TEST(BidiClientSpec, SubscriptionCleanupUsesAcknowledgedIds) {
    boost::asio::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    auto client = std::make_shared<bidi::Client>(session);
    std::vector<boost::json::object> unsubscribes;
    int subscribes = 0;
    session->set_transport_sender([&](const std::string &method,
                                      const boost::json::object &params,
                                      std::chrono::milliseconds,
                                      auto complete) {
        if (method == "session.subscribe") {
            EXPECT_EQ(params.at("contexts"),
                      boost::json::array{"tab" + std::to_string(subscribes)});
            complete(true,
                     {{"subscription", "sub" + std::to_string(subscribes++)}},
                     "", "");
        } else {
            EXPECT_EQ(method, "session.unsubscribe");
            unsubscribes.push_back(params);
            complete(true, {}, "", "");
        }
    });

    auto one =
        client->subscribe({"log.entryAdded"}, {"tab0"}).as_boost_future();
    auto two =
        client->subscribe({"log.entryAdded"}, {"tab1"}).as_boost_future();
    io.run();
    auto first = one.get();
    auto second = two.get();
    EXPECT_TRUE(first.is_active());
    EXPECT_TRUE(second.is_active());

    first = {};
    io.restart();
    io.run();
    ASSERT_EQ(unsubscribes.size(), 1U);
    const boost::json::object first_cleanup{
        {"subscriptions", boost::json::array{"sub0"}}};
    EXPECT_EQ(unsubscribes[0], first_cleanup);

    session->disconnect();
    io.restart();
    io.run();
    ASSERT_EQ(unsubscribes.size(), 2U);
    const boost::json::object shutdown_cleanup{
        {"subscriptions", boost::json::array{"sub1"}}};
    EXPECT_EQ(unsubscribes[1], shutdown_cleanup);
}

TEST(BidiClientSpec, CancelledSubscriptionCompletesBeforeBrowserConfirmation) {
    net::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    auto client = std::make_shared<bidi::Client>(session);
    std::function<void(bool, const boost::json::object &, const std::string &,
                       const std::string &)>
        confirm;
    std::vector<boost::json::object> unsubscribes;
    session->set_transport_sender(
        [&](const std::string &method, const boost::json::object &params,
            std::chrono::milliseconds, auto complete) {
            if (method == "session.subscribe") {
                confirm = std::move(complete);
            } else {
                EXPECT_EQ(method, "session.unsubscribe");
                unsubscribes.push_back(params);
                complete(true, {}, "", "");
            }
        });

    auto task = client->subscribe({"log.entryAdded"}, {});
    int completions = 0;
    task.finally([&](auto handle, auto error, std::exception_ptr failure) {
        EXPECT_FALSE(handle);
        EXPECT_FALSE(failure);
        EXPECT_EQ(error, net::error::operation_aborted);
        ++completions;
    });
    io.poll();
    ASSERT_TRUE(confirm);

    task.request_stop();
    io.poll();
    EXPECT_EQ(completions, 1);
    EXPECT_TRUE(unsubscribes.empty());
    EXPECT_EQ(session->test_pending_size(), 1U);

    confirm(true, {{"subscription", "cancelled-group"}}, "", "");
    io.run();
    EXPECT_EQ(completions, 1);
    EXPECT_EQ(session->test_pending_size(), 0U);
    ASSERT_EQ(unsubscribes.size(), 1U);
    EXPECT_EQ(unsubscribes.front().at("subscriptions"),
              boost::json::array{"cancelled-group"});
}

TEST(BidiClientSpec, InFlightCommandCompletesAfterClientAndSessionRelease) {
    boost::asio::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    auto client = std::make_shared<bidi::Client>(session);
    std::function<void(bool, const boost::json::object &, const std::string &,
                       const std::string &)>
        reply;
    session->set_transport_sender(
        [&](const std::string &, const boost::json::object &,
            std::chrono::milliseconds,
            auto complete) { reply = std::move(complete); });
    auto result = client->navigate("tab", "about:blank").as_boost_future();
    io.poll();
    ASSERT_TRUE(reply);

    std::weak_ptr<BiDiSession> lifetime = session;
    session.reset();
    client.reset();
    EXPECT_FALSE(lifetime.expired());
    reply(true, {}, "", "");
    io.run();
    ASSERT_EQ(result.wait_for(std::chrono::seconds(0)),
              std::future_status::ready);
    EXPECT_EQ(result.get(), "about:blank");
    EXPECT_TRUE(lifetime.expired());
}

TEST(BidiClientSpec, CancelsComposedCommandBeforeAndAfterSending) {
    boost::asio::io_context io;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    auto client = std::make_shared<bidi::Client>(session);
    std::function<void(bool, const boost::json::object &, const std::string &,
                       const std::string &)>
        reply;
    int sends = 0;
    int completions = 0;
    session->set_transport_sender(
        [&](const std::string &, const boost::json::object &,
            std::chrono::milliseconds, auto complete) {
            ++sends;
            reply = std::move(complete);
        });

    auto make_operation = [&] {
        return client->navigate("tab", "about:blank")
            .map([](const std::string &url) { return url; });
    };
    auto on_completion = [&](std::optional<std::string> value,
                             std::optional<boost::system::error_code> error,
                             std::exception_ptr exception) {
        ++completions;
        EXPECT_FALSE(value);
        EXPECT_FALSE(exception);
        EXPECT_EQ(error, boost::asio::error::operation_aborted);
    };

    auto before = make_operation();
    before.request_stop();
    before.finally(on_completion);
    io.run();
    EXPECT_EQ(sends, 0);
    EXPECT_EQ(completions, 1);

    auto after = make_operation();
    after.finally(on_completion);
    io.restart();
    io.poll();
    EXPECT_EQ(sends, 1);
    ASSERT_TRUE(reply);
    after.request_stop();
    io.run();
    EXPECT_EQ(completions, 2);
    EXPECT_EQ(session->test_pending_size(), 0U);

    reply(true, {}, "", "");
    io.restart();
    io.run();
    EXPECT_EQ(completions, 2);
}
