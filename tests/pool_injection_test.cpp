import webdriverclient.asyncx;
#include <atomic>
import webdriverclient.deps.boost;
#include <future>
#include <gtest/gtest.h>
#include <thread>

using namespace std::chrono_literals;

TEST(PoolInjection, FromFutureRunsOnInjectedPoolThread) {
    auto pool = std::make_shared<boost::asio::thread_pool>(1);

    std::atomic<std::thread::id> pool_thread_id{};
    std::promise<void> ready;
    auto ready_f = ready.get_future();

    // Post a task to capture one of the pool thread ids and signal ready.
    boost::asio::post(*pool, [&] {
        pool_thread_id.store(std::this_thread::get_id());
        ready.set_value();
    });

    // Wait for pool thread to capture its id
    ready_f.wait();

    // deferred future: its callable will run in the thread that calls get()
    std::atomic<std::thread::id> deferred_get_thread_id{};
    auto fut = std::async(std::launch::deferred, [&]() {
        deferred_get_thread_id.store(std::this_thread::get_id());
        return 12345;
    });

    // The first observer posts get() onto this pool.
    auto a = asyncx::Async<int>::from_future(boost::asio::system_executor{},
                                             std::move(fut), pool);
    std::promise<void> checkpoint;
    auto checked = checkpoint.get_future();
    boost::asio::post(*pool, [&] { checkpoint.set_value(); });
    ASSERT_EQ(checked.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(deferred_get_thread_id.load(), std::thread::id{});

    std::promise<int> done;
    auto done_f = done.get_future();

    a.finally([&](std::optional<int> v,
                  [[maybe_unused]] std::optional<asyncx::EC> ec,
                  const std::exception_ptr &ep) {
        if (v) {
            done.set_value(*v);
        } else {
            done.set_exception(
                ep ? ep
                   : std::make_exception_ptr(std::runtime_error("no value")));
        }
    });

    // wait for completion
    auto res = done_f.get();
    EXPECT_EQ(res, 12345);
    // Both ids should be set and equal
    ASSERT_NE(pool_thread_id.load(), std::thread::id{});
    ASSERT_NE(deferred_get_thread_id.load(), std::thread::id{});
    EXPECT_EQ(pool_thread_id.load(), deferred_get_thread_id.load());

    pool->join();
}

TEST(PoolInjection, FromFutureKeepsInjectedPoolAliveThroughConsumption) {
    boost::asio::io_context io;
    auto joined = std::make_shared<std::promise<void>>();
    auto pool_joined = joined->get_future();
    auto pool = std::shared_ptr<boost::asio::thread_pool>(
        new boost::asio::thread_pool(1),
        [joined](boost::asio::thread_pool *workers) {
            delete workers;
            joined->set_value();
        });
    auto source = std::async(std::launch::deferred, [] { return 42; });
    auto task = asyncx::Async<int>::from_future(io.get_executor(),
                                                std::move(source), pool);
    pool.reset();
    EXPECT_EQ(pool_joined.wait_for(0ms), std::future_status::timeout);

    auto result = task.as_boost_future();
    io.run_for(2s);
    ASSERT_EQ(result.wait_for(0ms), std::future_status::ready);
    EXPECT_EQ(result.get(), 42);
    EXPECT_EQ(pool_joined.wait_for(2s), std::future_status::ready);
}

TEST(PoolInjection, CancelBeforeConsumptionSkipsDeferredFuture) {
    boost::asio::io_context io;
    auto pool = std::make_shared<boost::asio::thread_pool>(1);
    std::atomic<int> calls{0};
    auto source = std::async(std::launch::deferred, [&] { return ++calls; });
    auto task = asyncx::Async<int>::from_future(io.get_executor(),
                                                std::move(source), pool);
    task.request_stop();
    auto result = task.as_boost_future();
    pool->join();
    io.run();

    ASSERT_EQ(result.wait_for(0ms), std::future_status::ready);
    try {
        (void)result.get();
        ADD_FAILURE() << "Expected cancellation before consuming the future";
    } catch (const boost::system::system_error &error) {
        EXPECT_EQ(error.code(), boost::asio::error::operation_aborted);
    }
    EXPECT_EQ(calls.load(), 0);
}

TEST(PoolInjection, CancellingActiveFutureReleasesObserverExecutor) {
    auto io = std::make_unique<boost::asio::io_context>();
    auto pool = std::make_shared<boost::asio::thread_pool>(1);
    std::promise<void> started_work;
    auto started = started_work.get_future();
    std::promise<void> allow_finish;
    auto allowed = allow_finish.get_future();
    std::promise<void> exited_io;
    auto exited = exited_io.get_future();
    auto source = std::async(std::launch::deferred, [&] {
        started_work.set_value();
        allowed.wait();
        return 7;
    });
    auto task = asyncx::Async<int>::from_future(io->get_executor(),
                                                std::move(source), pool);
    auto result = task.as_boost_future();
    std::jthread worker([&] {
        io->run();
        exited_io.set_value();
    });

    EXPECT_EQ(started.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(exited.wait_for(0ms), std::future_status::timeout);
    task.request_stop();
    const auto cancelled = result.wait_for(1s);
    const auto released = exited.wait_for(1s);
    if (cancelled == std::future_status::ready &&
        released == std::future_status::ready) {
        worker.join();
        task = {};
        io.reset();
    }
    allow_finish.set_value();
    pool->join();
    if (worker.joinable()) {
        worker.join();
    }

    EXPECT_EQ(released, std::future_status::ready);
    ASSERT_EQ(cancelled, std::future_status::ready);
    try {
        (void)result.get();
        ADD_FAILURE() << "Expected cancellation while the future was running";
    } catch (const boost::system::system_error &error) {
        EXPECT_EQ(error.code(), boost::asio::error::operation_aborted);
    }
}

TEST(PoolInjection, VoidFutureCompletesOnObserverExecutor) {
    boost::asio::io_context io;
    auto pool = std::make_shared<boost::asio::thread_pool>(1);
    auto future = std::async(std::launch::deferred, [] {});
    auto task = asyncx::Async<void>::from_future(io.get_executor(),
                                                 std::move(future), pool);
    auto done = task(boost::asio::use_future_t<>{});
    io.run_for(2s);
    ASSERT_EQ(done.wait_for(0ms), std::future_status::ready);
    EXPECT_NO_THROW(done.get());
}

TEST(PoolInjection, CancellationReleasesAStoppedInjectedPool) {
    boost::asio::io_context io;
    auto joined = std::make_shared<std::promise<void>>();
    auto pool_joined = joined->get_future();
    auto pool = std::shared_ptr<boost::asio::thread_pool>(
        new boost::asio::thread_pool(1),
        [joined](boost::asio::thread_pool *workers) {
            delete workers;
            joined->set_value();
        });
    std::promise<void> started;
    auto started_work = started.get_future();
    std::promise<void> allow;
    auto allowed = allow.get_future().share();
    boost::asio::post(*pool, [&started, allowed] {
        started.set_value();
        allowed.wait();
    });
    EXPECT_EQ(started_work.wait_for(2s), std::future_status::ready);
    std::atomic<int> calls{0};
    auto future = std::async(std::launch::deferred, [&] { return ++calls; });
    auto task = asyncx::Async<int>::from_future(io.get_executor(),
                                                std::move(future), pool);
    auto result = task.as_boost_future();
    pool->stop();
    pool.reset();
    task.request_stop();
    allow.set_value();
    io.run_for(2s);

    ASSERT_EQ(result.wait_for(0ms), std::future_status::ready);
    EXPECT_THROW(result.get(), boost::system::system_error);
    EXPECT_EQ(pool_joined.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(calls.load(), 0);
}

TEST(PoolInjection, DiscardingRunningFutureDoesNotBlockIoHandler) {
    boost::asio::io_context io;
    std::promise<void> allow_finish;
    auto allowed = allow_finish.get_future().share();
    auto source = std::async(std::launch::async, [allowed] {
        allowed.wait();
        return 7;
    });
    auto task =
        asyncx::Async<int>::from_future(io.get_executor(), std::move(source));
    std::promise<void> discard_complete;
    auto discarded = discard_complete.get_future();
    boost::asio::post(io,
                      [task = std::move(task), &discard_complete]() mutable {
                          task = {};
                          discard_complete.set_value();
                      });
    std::jthread worker([&] { io.run(); });

    const auto status = discarded.wait_for(2s);
    allow_finish.set_value();
    EXPECT_EQ(status, std::future_status::ready);
}
