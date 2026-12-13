import webdriverclient.bidi.connection_builder;
import webdriverclient.bidi.core;
#include "test_http_server.hpp"

#include <gtest/gtest.h>

namespace bidi::core {
namespace {

using net::ip::tcp;

auto reject_upgrade(tcp::acceptor &acceptor,
                    std::string target = "/session/test")
    -> net::awaitable<void> {
    auto socket = co_await acceptor.async_accept(net::use_awaitable_t<>{});
    beast::flat_buffer buffer;
    beast::http::request<beast::http::empty_body> upgrade;
    co_await beast::http::async_read(socket, buffer, upgrade,
                                     net::use_awaitable_t<>{});
    const auto endpoint = acceptor.local_endpoint();
    auto host = endpoint.address().to_string();
    if (endpoint.address().is_v6()) {
        host = "[" + host + "]";
    }
    EXPECT_EQ(upgrade.target(), target);
    EXPECT_EQ(upgrade[beast::http::field::host],
              host + ":" + std::to_string(endpoint.port()));

    beast::http::response<beast::http::empty_body> response(
        beast::http::status::bad_request, upgrade.version());
    response.prepare_payload();
    co_await beast::http::async_write(socket, response,
                                      net::use_awaitable_t<>{});
}

TEST(WebSocketClientTest, ReportsUpgradeFailureOnce) {
    using namespace std::chrono_literals;
    net::io_context ioc;
    tcp::acceptor acceptor(ioc,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    WebSocketClient client(ioc);
    int connects = 0;
    int transport_errors = 0;

    net::co_spawn(ioc, reject_upgrade(acceptor), [](std::exception_ptr error) {
        if (error) {
            EXPECT_NO_THROW(std::rethrow_exception(error));
        }
    });

    client.set_error_handler([&](boost::system::error_code ec) {
        EXPECT_EQ(ec, ws::error::upgrade_declined);
        ++transport_errors;
    });
    client.async_connect(
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) +
            "/session/test",
        [&](boost::system::error_code ec) {
            EXPECT_EQ(ec, ws::error::upgrade_declined);
            ++connects;
        });

    ioc.run_for(5s);
    EXPECT_TRUE(ioc.stopped());
    EXPECT_EQ(connects, 1);
    EXPECT_EQ(transport_errors, 1);
}

TEST(WebSocketClientTest, QueryWithoutPathUsesRootRequestTarget) {
    using namespace std::chrono_literals;
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    auto observed =
        net::co_spawn(io, reject_upgrade(acceptor, "/?session=a%2Fb&value=%23"),
                      net::use_future_t<>{});
    WebSocketClient client(io);
    std::optional<boost::system::error_code> result;
    client.async_connect(
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) +
            "?session=a%2Fb&value=%23",
        [&](auto error) { result = error; });

    io.run_for(3s);
    ASSERT_EQ(observed.wait_for(0s), std::future_status::ready);
    EXPECT_NO_THROW(observed.get());
    EXPECT_EQ(result, ws::error::upgrade_declined);
}

TEST(WebSocketClientTest, Ipv6PreservesHostBracketsAndEncodedTarget) {
    using namespace std::chrono_literals;
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v6::loopback(), 0));
    auto observed =
        net::co_spawn(io, reject_upgrade(acceptor, "/session%2Fid?key=%3f"),
                      net::use_future_t<>{});
    WebSocketClient client(io);
    std::optional<boost::system::error_code> result;
    client.async_connect(
        "WS://[::1]:" + std::to_string(acceptor.local_endpoint().port()) +
            "/session%2Fid?key=%3f",
        [&](auto error) { result = error; });

    io.run_for(3s);
    ASSERT_EQ(observed.wait_for(0s), std::future_status::ready);
    EXPECT_NO_THROW(observed.get());
    EXPECT_EQ(result, ws::error::upgrade_declined);
}

TEST(WebSocketClientTest, InvalidEndpointDoesNotConsumeTheConnection) {
    using namespace std::chrono_literals;
    using boost::system::errc::make_error_code;
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    auto observed =
        net::co_spawn(io, reject_upgrade(acceptor), net::use_future_t<>{});
    WebSocketClient client(io);
    int invalid = 0;
    int upgrades = 0;
    constexpr std::string_view malformed[]{"ws://127.0.0.1:1/session#fragment",
                                           "ws:///session",
                                           "ws://127.0.0.1:65536/",
                                           "ws://127.0.0.1:/",
                                           "ws://user@127.0.0.1:1/",
                                           "ws://[::1/session",
                                           "ws://127.0.0.1:0/",
                                           "ws://127.0.0.1:1/%zz",
                                           "ws://127.0.0.1%00.invalid:1/"};
    for (const auto endpoint : malformed) {
        client.async_connect(endpoint, [&](auto error) {
            EXPECT_EQ(error,
                      make_error_code(boost::system::errc::invalid_argument));
            ++invalid;
        });
    }
    client.async_connect("wss://127.0.0.1:1/", [&](auto error) {
        EXPECT_EQ(error,
                  make_error_code(boost::system::errc::protocol_not_supported));
        ++invalid;
    });
    client.async_connect(
        "127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) +
            "/session/test",
        [&](auto error) {
            EXPECT_EQ(error, ws::error::upgrade_declined);
            ++upgrades;
        });

    io.run_for(3s);
    EXPECT_EQ(invalid, std::size(malformed) + 1);
    EXPECT_EQ(upgrades, 1);
    ASSERT_EQ(observed.wait_for(0s), std::future_status::ready);
    EXPECT_NO_THROW(observed.get());
}

TEST(WebSocketClientTest, FailedUpgradeRollsBackOwnedHttpSession) {
    using namespace std::chrono_literals;
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    auto refused =
        net::co_spawn(io, reject_upgrade(acceptor), net::use_future_t<>{});

    std::atomic<int> deletions{0};
    testing::TestHttpServer http;
    const auto endpoint =
        "ws://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) +
        "/session/test";
    http.add_handler("/session", [&](const testing::HttpRequest &request) {
        EXPECT_EQ(request.method, "POST");
        return testing::HttpResponse::json(
            boost::json::serialize(boost::json::object{
                {"value",
                 boost::json::object{
                     {"sessionId", "test"},
                     {"capabilities",
                      boost::json::object{{"webSocketUrl", endpoint}}}}}}));
    });
    http.add_handler("/session/test", [&](const testing::HttpRequest &request) {
        EXPECT_EQ(request.method, "DELETE");
        ++deletions;
        return testing::HttpResponse::json(R"({"value":null})");
    });
    http.start();

    auto operation = connect_to(http.base_url()).connect(io);
    auto result = net::co_spawn(io, operation(), net::use_future_t<>{});
    io.run_for(5s);

    ASSERT_EQ(refused.wait_for(0s), std::future_status::ready);
    EXPECT_NO_THROW(refused.get());
    ASSERT_EQ(result.wait_for(0s), std::future_status::ready);
    try {
        (void)result.get();
        ADD_FAILURE() << "Expected the rejected upgrade to fail";
    } catch (const std::runtime_error &error) {
        EXPECT_TRUE(std::string_view(error.what())
                        .starts_with("Failed to connect to BiDi WebSocket"));
    }
    EXPECT_EQ(deletions.load(), 1);
}

} // namespace
} // namespace bidi::core
