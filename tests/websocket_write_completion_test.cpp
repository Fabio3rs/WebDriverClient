import webdriverclient.bidi.core;

#include <gtest/gtest.h>

#include <memory>

namespace bidi::core {
namespace {

TEST(WebSocketWriteCompletionTest,
     UnconnectedSendCompletesOnAssociatedExecutor) {
    net::io_context transport_context;
    net::io_context callback_context;
    WebSocketClient client(transport_context);
    int completions = 0;

    client.async_send(
        "hello",
        net::bind_executor(callback_context.get_executor(),
                           [record = std::make_unique<int>(0),
                            &completions](boost::system::error_code ec) {
                               EXPECT_EQ(ec, net::error::not_connected);
                               completions += ++*record;
                           }));

    EXPECT_EQ(completions, 0);
    transport_context.run();
    EXPECT_EQ(completions, 0);
    callback_context.run();
    EXPECT_EQ(completions, 1);
}

TEST(WebSocketWriteCompletionTest, TransportClosesDuringResolve) {
    net::io_context ioc;
    WebSocketClient client(ioc);
    int connects = 0;
    int closes = 0;

    client.async_connect("ws://127.0.0.1:1", [&](boost::system::error_code ec) {
        EXPECT_EQ(ec, net::error::operation_aborted);
        ++connects;
    });
    client.async_close([&](boost::system::error_code ec) {
        EXPECT_FALSE(ec) << ec.message();
        EXPECT_EQ(connects, 1);
        ++closes;
    });

    ioc.run();
    EXPECT_EQ(connects, 1);
    EXPECT_EQ(closes, 1);
}

} // namespace
} // namespace bidi::core
