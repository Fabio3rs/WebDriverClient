import webdriverclient.bidi.core;

#include <gtest/gtest.h>

#include <thread>

namespace bidi::core {
namespace {

TEST(BiDiPendingRequestsStress, CompletesEveryTimeoutOnce) {
    using namespace std::chrono_literals;
    net::io_context ioc;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(ioc));
    session->set_transport_sender([](const std::string &,
                                     const boost::json::object &,
                                     std::chrono::milliseconds, auto) {});

    constexpr int count = 1000;
    std::unordered_map<id_type, int> completions;
    for (int request = 0; request < count; ++request) {
        session->send_command(
            "script.evaluate", boost::json::object{{"expression", "1+1"}},
            [&](const ParsedResponse &response) {
                EXPECT_TRUE(response.timeout_expired);
                ++completions[response.id];
            },
            1ms + std::chrono::milliseconds(request % 10));
    }

    std::jthread worker([&ioc] { ioc.run_for(5s); });
    ioc.run_for(5s);
    worker.join();

    EXPECT_EQ(completions.size(), count);
    for (const auto &[id, calls] : completions) {
        EXPECT_EQ(calls, 1) << id;
    }
    EXPECT_EQ(session->test_pending_size(), 0U);
}

} // namespace
} // namespace bidi::core
