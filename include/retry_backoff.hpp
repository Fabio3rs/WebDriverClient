#pragma once
/**
 * @file retry_backoff.hpp
 * @brief Exponential backoff retry logic with zero busy-wait.
 *
 * Architectural rationale:
 * - Zero busy-wait: Retry delays use boost::asio::steady_timer for native
 *   kernel suspension (epoll/kqueue/IOCP). No sleep() or polling loops.
 * - Exponential backoff: Configurable multiplier and max delay prevent
 *   overwhelming failing services while allowing fast recovery.
 * - Jitter: Randomized delay prevents thundering herd when multiple clients
 *   retry simultaneously after shared service failure.
 * - Integration with asyncx: Lazy evaluation model - retry chain is built
 *   but not executed until terminal operation (.finally, co_await).
 * - Cooperative cancellation: Respects stop_token for clean shutdown during
 *   retry sequences without busy-wait polling.
 *
 * Performance characteristics:
 * - Native kernel suspension for retry delays (no CPU waste)
 * - Configurable retry policy per operation
 * - Optional retry hooks for logging/metrics
 *
 * Usage pattern:
 * @code
 * RetryPolicy policy{.max_tries = 5, .first_delay = 100ms, .multiplier = 2.0};
 * auto result = co_await retry_with_backoff<Result>(
 *     [&]() { return make_network_request(); },
 *     executor,
 *     policy
 * );
 * @endcode
 *
 * Integration with architecture:
 * - Used by BiDi client for transient network failures
 * - Works with pool-based allocation (minimal overhead per retry)
 * - Respects strand serialization when used within BiDi session
 */

#include "asyncx.hpp"
#include <algorithm>
#include <boost/asio.hpp>
#include <cmath>
#include <random>
#include <type_traits>

namespace bidi {

namespace net = boost::asio;

constexpr int DEFAULT_MAX_TRIES = 3;
constexpr std::chrono::milliseconds DEFAULT_FIRST_DELAY{200};
constexpr double DEFAULT_MULTIPLIER = 2.0;
constexpr std::chrono::milliseconds DEFAULT_MAX_DELAY{3000};
constexpr double DEFAULT_JITTER = 0.2;

struct RetryPolicy {
    int max_tries{DEFAULT_MAX_TRIES};
    std::chrono::milliseconds first_delay{DEFAULT_FIRST_DELAY};
    double multiplier{DEFAULT_MULTIPLIER}; // exponential backoff
    std::chrono::milliseconds max_delay{DEFAULT_MAX_DELAY};
    double jitter{DEFAULT_JITTER}; // ±20%
    std::function<bool(const asyncx::EC &)> is_retryable{
        [](const asyncx::EC &) { return true; }};
    // optional hook invoked before scheduling a retry: (tries, next_delay, ec)
    std::function<void(int, std::chrono::milliseconds, const asyncx::EC &)>
        on_retry;
};

namespace detail {

constexpr auto retry_timer_limit =
    std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::duration::max() / 2);

inline auto retry_delay(double milliseconds, const RetryPolicy &policy)
    -> std::chrono::milliseconds {
    const auto limit = policy.max_delay > std::chrono::milliseconds::zero()
                           ? std::min(policy.max_delay, retry_timer_limit)
                           : retry_timer_limit;
    const auto upper = static_cast<double>(limit.count());
    const auto bounded =
        std::isnan(milliseconds) ? 1.0 : std::clamp(milliseconds, 1.0, upper);
    return std::chrono::milliseconds(
        static_cast<std::chrono::milliseconds::rep>(bounded));
}

template <class T, class Factory>
auto run_retry(asyncx::Async<T> result, Factory make_attempt,
               RetryPolicy policy) -> net::awaitable<void> {
    const auto executor = co_await net::this_coro::executor;
    net::steady_timer timer(executor);
    auto backoff =
        retry_delay(static_cast<double>(policy.first_delay.count()), policy);
    const auto jitter = std::isfinite(policy.jitter)
                            ? std::clamp(policy.jitter, 0.0, 1.0)
                            : 0.0;
    std::optional<std::mt19937_64> rng;
    const auto max_tries = std::max(1, policy.max_tries);

    for (int attempt = 1;; ++attempt) {
        if (result.get_stop_token().stop_requested()) {
            throw boost::system::system_error(net::error::operation_aborted);
        }

        asyncx::EC failure;
        try {
            auto operation = std::invoke(make_attempt);
            if constexpr (std::is_void_v<T>) {
                co_await operation();
                result.fulfill();
            } else {
                result.fulfill(co_await operation());
            }
            co_return;
        } catch (const boost::system::system_error &error) {
            failure = error.code();
            if (failure == net::error::operation_aborted ||
                failure == boost::system::errc::operation_canceled ||
                attempt >= max_tries || !policy.is_retryable ||
                !policy.is_retryable(failure)) {
                throw;
            }
        }

        auto delay = backoff;
        if (jitter > 0.0) {
            if (!rng) {
                rng.emplace(std::random_device{}());
            }
            auto distribution = std::uniform_real_distribution<double>(
                1.0 - jitter, 1.0 + jitter);
            delay = retry_delay(static_cast<double>(backoff.count()) *
                                    distribution(*rng),
                                policy);
        }
        if (policy.on_retry) {
            try {
                policy.on_retry(attempt, delay, failure);
            } catch (...) {
                // Telemetry must not interrupt the operation.
            }
        }
        timer.expires_after(delay);
        co_await timer.async_wait(net::use_awaitable);
        backoff = retry_delay(
            static_cast<double>(backoff.count()) * policy.multiplier, policy);
    }
}

} // namespace detail

template <class T, class Factory>
auto retry_with_backoff(Factory make_attempt, net::any_io_executor executor,
                        const RetryPolicy &policy = {}) -> asyncx::Async<T> {
    using Operation = asyncx::Async<T>;
    return Operation::defer(executor, [make_attempt = std::move(make_attempt),
                                       policy](Operation result) mutable {
        auto strand = net::make_strand(result.get_executor());
        net::post(strand, [strand, make_attempt = std::move(make_attempt),
                           policy = std::move(policy), result]() mutable {
            auto signal = std::make_shared<net::cancellation_signal>();
            auto link = std::make_shared<asyncx::detail::StopCallback>(
                result.get_stop_token(),
                [strand, weak = std::weak_ptr(signal)] {
                    net::post(strand, [weak] {
                        if (auto active = weak.lock()) {
                            active->emit(net::cancellation_type::terminal);
                        }
                    });
                });
            auto work = detail::run_retry(result, std::move(make_attempt),
                                          std::move(policy));
            net::co_spawn(
                strand, std::move(work),
                net::bind_cancellation_slot(
                    signal->slot(),
                    [result, signal, link](std::exception_ptr failure) {
                        if (!failure) {
                            return;
                        }
                        try {
                            std::rethrow_exception(failure);
                        } catch (const boost::system::system_error &error) {
                            result.fail(error.code());
                        } catch (...) {
                            result.fail(failure);
                        }
                    }));
        });
    });
}

} // namespace bidi
