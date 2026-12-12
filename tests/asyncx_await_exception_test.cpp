#include <gtest/gtest.h>

import webdriverclient.asyncx;

using namespace asyncx;

struct TestException : public std::runtime_error {
    TestException() : std::runtime_error("test-ex") {}
};

TEST(AsyncxAwait, CallbackAwaitBorrowsResultDuringInvocation) {
    net::io_context io;
    int starts = 0;
    int observed = 0;
    auto task = Async<int>::defer(io.get_executor(), [&](Async<int> result) {
        ++starts;
        result.fulfill(42);
    });
    EXPECT_EQ(starts, 0);
    task.await([&](std::optional<std::reference_wrapper<int>> value,
                   std::optional<EC> error, std::exception_ptr failure) {
        EXPECT_FALSE(error);
        EXPECT_FALSE(failure);
        ASSERT_TRUE(value);
        observed = value->get();
    });
    io.run();
    EXPECT_EQ(starts, 1);
    EXPECT_EQ(observed, 42);
}

TEST(AsyncxAwait, VoidConversionOwnsLazyTaskAndPreservesException) {
    net::io_context io;
    int starts = 0;
    net::awaitable<void> operation =
        Async<int>::defer(io.get_executor(), [&](Async<int> result) {
            ++starts;
            result.fail(std::make_exception_ptr(TestException()));
        });
    EXPECT_EQ(starts, 0);
    auto completed =
        net::co_spawn(io, std::move(operation), net::use_future_t<>{});
    io.run();
    EXPECT_EQ(starts, 1);
    EXPECT_THROW(completed.get(), TestException);
}

TEST(AsyncxAwait, ResultAdaptersMoveValuesAndPreserveErrorCodes) {
    using Result = std::unique_ptr<int, void (*)(int *)>;
    net::io_context io;
    auto value = Async<Result>::make(io.get_executor());
    auto error = Async<Result>::make(io.get_executor());
    auto failure = Async<Result>::make(io.get_executor());
#if __has_include(<boost/outcome.hpp>)
    auto outcome_value = Async<Result>::make(io.get_executor());
#endif
    auto completed = net::co_spawn(
        io,
        [&]() -> net::awaitable<void> {
            auto received = co_await as_expected(value);
            EXPECT_TRUE(received && *received);
            if (received && *received) {
                EXPECT_EQ(**received, 42);
            }
            const auto failed = co_await as_expected(error);
            EXPECT_FALSE(failed);
            if (!failed) {
                EXPECT_EQ(failed.error(), net::error::timed_out);
            }
            const auto aborted = co_await as_expected(failure);
            EXPECT_FALSE(aborted);
            if (!aborted) {
                EXPECT_EQ(aborted.error(), net::error::operation_aborted);
            }
#if __has_include(<boost/outcome.hpp>)
            auto received_outcome = co_await as_result(outcome_value);
            EXPECT_TRUE(received_outcome && received_outcome.value());
            if (received_outcome && received_outcome.value()) {
                EXPECT_EQ(*received_outcome.value(), 43);
            }
            const auto outcome_error = co_await as_result(error);
            EXPECT_FALSE(outcome_error);
            if (!outcome_error) {
                EXPECT_EQ(outcome_error.error(), net::error::timed_out);
            }
#endif
        },
        net::use_future_t<>{});
    const auto delete_value = [](int *n) { delete n; };
    value.fulfill(Result(new int(42), delete_value));
    error.fail(net::error::make_error_code(net::error::timed_out));
    failure.fail(std::make_exception_ptr(TestException()));
#if __has_include(<boost/outcome.hpp>)
    outcome_value.fulfill(Result(new int(43), delete_value));
#endif
    io.run();
    EXPECT_NO_THROW(completed.get());
}

TEST(AsyncxAwait, ThrowingValuePublicationCompletesWithStoredException) {
    struct ThrowingValue {
        ThrowingValue() = default;
        ThrowingValue(ThrowingValue &&) { throw TestException(); }
        auto operator=(ThrowingValue &&) -> ThrowingValue & {
            throw TestException();
        }
    };
    net::io_context io;
    auto task = Async<ThrowingValue>::make(io.get_executor());
    std::exception_ptr delivered;
    task.finally([&](std::optional<ThrowingValue> value,
                     std::optional<EC> error, std::exception_ptr failure) {
        EXPECT_FALSE(value);
        EXPECT_FALSE(error);
        delivered = failure;
    });
    EXPECT_NO_THROW(task.fulfill(ThrowingValue{}));
    io.run();
    ASSERT_TRUE(delivered);
    EXPECT_THROW(std::rethrow_exception(delivered), TestException);
}

TEST(AsyncxAwait, WeakPublicationDeliversThrowingCopyAndMove) {
    struct ThrowingValue {
        ThrowingValue() = default;
        ThrowingValue(const ThrowingValue &) { throw TestException(); }
        ThrowingValue(ThrowingValue &&) { throw TestException(); }
        auto operator=(const ThrowingValue &) -> ThrowingValue & {
            throw TestException();
        }
        auto operator=(ThrowingValue &&) -> ThrowingValue & {
            throw TestException();
        }
    };
    for (const bool move_result : {false, true}) {
        SCOPED_TRACE(move_result);
        net::io_context io;
        auto task = Async<ThrowingValue>::make(io.get_executor());
        auto result = task.as_boost_future();
        const ThrowingValue value;
        if (move_result) {
            task.weak().try_fulfill(ThrowingValue{});
        } else {
            task.weak().try_fulfill(value);
        }
        task.fail(net::error::make_error_code(net::error::operation_aborted));
        io.run_for(std::chrono::seconds(1));
        ASSERT_EQ(result.wait_for(std::chrono::seconds(0)),
                  std::future_status::ready);
        EXPECT_THROW(result.get(), TestException);
    }
}

TEST(AsyncxAwait, ThrowingResultCopyCompletesObserverWithOriginalException) {
    struct ThrowingCopy {
        ThrowingCopy() = default;
        ThrowingCopy(ThrowingCopy &&) noexcept = default;
        ThrowingCopy(const ThrowingCopy &) { throw TestException(); }
    };

    net::io_context io;
    const auto task = Async<ThrowingCopy>::make(io.get_executor());
    std::exception_ptr delivered;
    task.finally([&](std::optional<ThrowingCopy> value, std::optional<EC> error,
                     std::exception_ptr failure) {
        EXPECT_FALSE(value);
        EXPECT_FALSE(error);
        delivered = failure;
    });
    task.fulfill(ThrowingCopy{});
    EXPECT_NO_THROW(io.run());
    ASSERT_TRUE(delivered);
    EXPECT_THROW(std::rethrow_exception(delivered), TestException);
}

TEST(AsyncxAwait, ReadyVoidCallbackCanDestroyLastHandle) {
    net::io_context io;
    std::optional task{Async<void>::make(io.get_executor())};
    task->fail(std::make_exception_ptr(TestException()));

    std::exception_ptr delivered;
    task->finally(
        [&](std::optional<EC> error, const std::exception_ptr &failure) {
            EXPECT_FALSE(error);
            task.reset();
            delivered = failure;
        });
    ASSERT_TRUE(delivered);
    EXPECT_THROW(std::rethrow_exception(delivered), TestException);
}

TEST(AsyncxAwait, ReadyCompletionTokensDoNotInvokeHandlersInline) {
    net::io_context io;
    auto strand = net::make_strand(io);
    auto value_task = Async<int>::make(strand);
    auto void_task = Async<void>::make(strand);
    value_task.fulfill(42);
    void_task.fulfill();

    int completions = 0;
    net::post(strand, [&] {
        value_task(net::bind_executor(strand, [&](EC error, int value) {
            EXPECT_FALSE(error);
            EXPECT_EQ(value, 42);
            EXPECT_TRUE(strand.running_in_this_thread());
            ++completions;
        }));
        void_task(net::bind_executor(strand, [&](EC error) {
            EXPECT_FALSE(error);
            EXPECT_TRUE(strand.running_in_this_thread());
            ++completions;
        }));
        EXPECT_EQ(completions, 0);
    });
    io.run();
    EXPECT_EQ(completions, 2);
}

TEST(AsyncxAwait, PendingCompletionTokenKeepsBothExecutorsAlive) {
    net::io_context source;
    net::io_context target;
    auto task = Async<int>::make(source.get_executor());
    int delivered = 0;
    task(net::bind_executor(target.get_executor(), [&](EC error, int value) {
        EXPECT_FALSE(error);
        delivered = value;
    }));

    EXPECT_EQ(source.poll(), 0u);
    EXPECT_EQ(target.poll(), 0u);
    EXPECT_FALSE(source.stopped());
    EXPECT_FALSE(target.stopped());
    task.fulfill(42);
    source.run();
    target.run();
    EXPECT_EQ(delivered, 42);
}

TEST(AsyncxAwait, PendingCompletionDispatchesOnItsAssociatedStrand) {
    net::io_context io;
    auto strand = net::make_strand(io);
    auto task = Async<void>::make(strand);
    bool completed = false;
    task(net::bind_executor(strand, [&](EC error) {
        EXPECT_FALSE(error);
        EXPECT_TRUE(strand.running_in_this_thread());
        completed = true;
    }));

    net::post(strand, [&] {
        task.fulfill();
        net::post(strand, [&] { EXPECT_TRUE(completed); });
    });
    io.run();
    EXPECT_TRUE(completed);
}

TEST(AsyncxAwait, UnboundCompletionTokenUsesTaskExecutor) {
    net::io_context io;
    auto strand = net::make_strand(io);
    auto task = Async<void>::make(strand);
    task.fulfill();

    int completions = 0;
    task([&](EC error) {
        EXPECT_FALSE(error);
        EXPECT_TRUE(strand.running_in_this_thread());
        ++completions;
    });
    io.run();
    EXPECT_EQ(completions, 1);
}

TEST(AsyncxAwait, CancellationOfTypeNoneLeavesPendingTaskRunning) {
    net::io_context io;
    net::cancellation_signal signal;
    auto task = Async<void>::make(io.get_executor());
    auto token = task.get_stop_token();
    bool completed = false;
    task(net::bind_cancellation_slot(
        signal.slot(), net::bind_executor(io.get_executor(), [&](EC error) {
            EXPECT_EQ(error, net::error::operation_aborted);
            EXPECT_FALSE(signal.slot().has_handler());
            completed = true;
        })));

    signal.emit(net::cancellation_type::none);
    EXPECT_FALSE(token.stop_requested());
    signal.emit(net::cancellation_type::terminal);
    EXPECT_TRUE(token.stop_requested());
    task.fail(EC{net::error::operation_aborted});
    io.run();
    EXPECT_TRUE(completed);
}

TEST(AsyncxAwait, RethrowsStoredExceptionPtr) {
    net::io_context io;
    auto task = Async<int>::make(io.get_executor());
    task.fail(std::make_exception_ptr(TestException()));

    std::exception_ptr delivered;
    net::co_spawn(io, task(), [&](std::exception_ptr failure, int) {
        delivered = failure;
    });
    io.run();
    ASSERT_TRUE(delivered);
    EXPECT_THROW(std::rethrow_exception(delivered), TestException);
}

TEST(AsyncxAwait, ExplicitAwaitableTokenPreservesDomainExceptions) {
    net::io_context io;
    auto value_task = Async<int>::make(io.get_executor());
    auto void_task = Async<void>::make(io.get_executor());
    value_task.fail(std::make_exception_ptr(TestException()));
    void_task.fail(std::make_exception_ptr(TestException()));
    auto value = net::co_spawn(io, value_task(net::use_awaitable_t<>{}),
                               net::use_future_t<>{});
    auto nothing = net::co_spawn(io, void_task(net::use_awaitable_t<>{}),
                                 net::use_future_t<>{});
    io.run();
    EXPECT_THROW(value.get(), TestException);
    EXPECT_THROW(nothing.get(), TestException);
}

TEST(AsyncxAwait, FutureTokenPreservesDomainExceptions) {
    net::io_context io;
    auto value_task = Async<int>::make(io.get_executor());
    auto void_task = Async<void>::make(io.get_executor());
    auto value = value_task.as_boost_future();
    auto nothing = void_task(net::use_future_t<>{});
    value_task.fail(std::make_exception_ptr(TestException()));
    void_task.fail(std::make_exception_ptr(TestException()));
    io.run();
    EXPECT_THROW(value.get(), TestException);
    EXPECT_THROW(nothing.get(), TestException);
}

TEST(AsyncxAwait, ExplicitTokensSupportResultsWithoutDefaultConstructor) {
    struct Result {
        explicit Result(int value) : value(value) {}
        int value;
    };

    net::io_context io;
    auto task = Async<Result>::make(io.get_executor());
    auto from_future = task(net::use_future_t<>{});
    auto from_awaitable = net::co_spawn(
        io,
        [task]() -> net::awaitable<int> {
            auto result = co_await task(net::use_awaitable_t<>{});
            co_return result.value;
        },
        net::use_future_t<>{});
    task.fulfill(Result(42));
    io.run();
    EXPECT_EQ(from_future.get().value, 42);
    EXPECT_EQ(from_awaitable.get(), 42);
}

TEST(AsyncxAwait, ExplicitTokensRetainTransportErrorCodes) {
    net::io_context io;
    auto task = Async<int>::make(io.get_executor());
    auto from_future = task(net::use_future_t<>{});
    auto from_awaitable = net::co_spawn(io, task(net::use_awaitable_t<>{}),
                                        net::use_future_t<>{});
    task.fail(EC{net::error::timed_out});
    io.run();

    for (auto *result : {&from_future, &from_awaitable}) {
        try {
            static_cast<void>(result->get());
            ADD_FAILURE() << "Expected the transport error";
        } catch (const boost::system::system_error &error) {
            EXPECT_EQ(error.code(), net::error::timed_out);
        }
    }
}

TEST(AsyncxAwait, CallbackReceivesErrorCodeForStoredException) {
    net::io_context io;
    auto task = Async<int>::make(io.get_executor());
    int completions = 0;
    task([&](EC error, int value) {
        EXPECT_EQ(error, net::error::operation_aborted);
        EXPECT_EQ(value, 0);
        ++completions;
    });
    task.fail(std::make_exception_ptr(TestException()));
    io.run();
    EXPECT_EQ(completions, 1);
}

TEST(AsyncxAwait, AwaitableRethrowsResultCopyException) {
    struct ThrowingCopy {
        ThrowingCopy() = default;
        ThrowingCopy(ThrowingCopy &&) noexcept = default;
        ThrowingCopy(const ThrowingCopy &) { throw TestException(); }
    };

    net::io_context io;
    auto task = Async<ThrowingCopy>::make(io.get_executor());
    task.fulfill(ThrowingCopy{});

    std::exception_ptr delivered;
    net::co_spawn(io, task(), [&](std::exception_ptr failure, ThrowingCopy) {
        delivered = failure;
    });
    io.run();
    ASSERT_TRUE(delivered);
    EXPECT_THROW(std::rethrow_exception(delivered), TestException);
}

TEST(AsyncxAwait, AwaitableOwnsTemporaryVoidResultAndPreservesFailure) {
    net::io_context ioc;
    auto awaitable = [&] {
        auto task = Async<void>::make(ioc.get_executor());
        task.fail(std::make_exception_ptr(TestException{}));
        return task();
    }();

    std::exception_ptr error;
    net::co_spawn(ioc, std::move(awaitable),
                  [&](std::exception_ptr failure) { error = failure; });
    ioc.run();
    ASSERT_TRUE(error);
    EXPECT_THROW(std::rethrow_exception(error), TestException);
}

TEST(AsyncxAwait, AwaitableOwnsTemporaryValueResult) {
    net::io_context ioc;
    auto awaitable = [&] {
        auto task = Async<int>::make(ioc.get_executor());
        task.fulfill(42);
        return task();
    }();

    int value = 0;
    net::co_spawn(ioc, std::move(awaitable),
                  [&](std::exception_ptr error, int result) {
                      EXPECT_FALSE(error);
                      value = result;
                  });
    ioc.run();
    EXPECT_EQ(value, 42);
}
