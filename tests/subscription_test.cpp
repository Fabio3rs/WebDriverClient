#include "SubscriptionManager.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>

#include <gtest/gtest.h>

using namespace bidi::ws;

TEST(SubscriptionManager, SubscribeAndDispatch) {
    boost::asio::io_context io;
    SubscriptionManager mgr{io.get_executor()};
    bool called = false;
    SubscriptionHandle handle;

    boost::asio::post(mgr.executor(), [&] {
        handle = mgr.subscribe("topic1", [&](std::string_view payload) {
            called = true;
            EXPECT_EQ(payload, "hello");
        });
    });

    boost::asio::post(mgr.executor(), [&] { mgr.dispatch("topic1", "hello"); });

    io.run();
    EXPECT_TRUE(called);
}

TEST(SubscriptionManager, UnsubscribeOnDestroy) {
    boost::asio::io_context io;
    SubscriptionManager mgr{io.get_executor()};
    bool called = false;

    boost::asio::post(mgr.executor(), [&] {
        {
            auto handle = mgr.subscribe(
                "topic2", [&](std::string_view) { called = true; });
            (void)handle;
        }
    });

    boost::asio::post(mgr.executor(), [&] { mgr.dispatch("topic2", "x"); });

    io.run();
    EXPECT_FALSE(called);
}

TEST(SubscriptionManager, ReplacingHandleCancelsPreviousRegistration) {
    boost::asio::io_context io;
    SubscriptionManager manager(io);
    SubscriptionHandle handle;
    int calls = 0;

    boost::asio::post(manager.executor(), [&] {
        handle = manager.subscribe("topic", [&](std::string_view) {
            ADD_FAILURE() << "Replaced callback was invoked";
        });
        handle = manager.subscribe("topic", [&](std::string_view) {
            handle.cancel();
            ++calls;
        });
        manager.dispatch("topic", "first");
        manager.dispatch("topic", "second");
    });

    io.run();
    EXPECT_FALSE(handle.valid());
    EXPECT_EQ(calls, 1);
}
