#pragma once
/**
 * @file resilience.hpp
 * @brief Resilience patterns for BiDi operations
 *
 * Provides retry logic with exponential backoff and timeout operations with
 * fallback values. These patterns help build robust automation that can handle
 * transient failures and timing constraints.
 *
 * Architectural patterns:
 * - Retry: Iterative resilience for transient failures
 * - Timeout: Temporal constraints with graceful degradation
 */

#include "retry_backoff.hpp"
#include <chrono>

namespace bidi::resilience {

struct RetryPolicy {
    int max_attempts = 3;
    std::chrono::milliseconds base_delay{100};
    static auto exponential(int attempts) -> RetryPolicy {
        RetryPolicy policy;
        policy.max_attempts = attempts;
        return policy;
    }
};

inline auto backoff_policy(const RetryPolicy &config) -> bidi::RetryPolicy {
    bidi::RetryPolicy policy;
    policy.max_tries = config.max_attempts;
    policy.first_delay = config.base_delay;
    policy.max_delay = std::chrono::milliseconds::zero();
    policy.jitter = 0.0;
    return policy;
}

template <typename T, typename Fallback>
[[nodiscard]] auto timeout_or(asyncx::Async<T> operation,
                              std::chrono::milliseconds timeout,
                              Fallback fallback) -> asyncx::Async<T> {
    auto executor = operation.get_executor();
    auto bounded = asyncx::timeout(std::move(operation), executor, timeout);
    return asyncx::Async<T>::defer(
        executor,
        [bounded = std::move(bounded),
         fallback = std::move(fallback)](asyncx::Async<T> result) mutable {
            asyncx::detail::pipe_completion(
                bounded, result,
                [fallback = std::move(fallback)](
                    asyncx::Async<T> target, std::optional<T> value,
                    std::optional<asyncx::EC> ec,
                    std::exception_ptr failure) mutable {
                    if (value) {
                        target.fulfill(std::move(*value));
                    } else if (ec == boost::asio::error::timed_out) {
                        target.fulfill(std::move(fallback));
                    } else {
                        asyncx::detail::forward_failure(target, ec, failure);
                    }
                });
        });
}

// The overload with an explicit executor waits until consumption to call the
// factory.
template <typename T, typename Factory>
[[nodiscard]] auto retry(Factory attempt_factory,
                         boost::asio::any_io_executor executor,
                         const RetryPolicy &policy = {}) -> asyncx::Async<T> {
    return retry_with_backoff<T>(std::move(attempt_factory),
                                 std::move(executor), backoff_policy(policy));
}

// With an implicit executor, the first lazy operation supplies that executor.
template <typename T, typename Factory>
[[nodiscard]] auto retry(Factory attempt_factory,
                         const RetryPolicy &policy = {}) -> asyncx::Async<T> {
    auto first_attempt = std::invoke(attempt_factory);
    auto executor = first_attempt.get_executor();
    return retry<T>(
        [factory = std::move(attempt_factory),
         first = std::optional(std::move(first_attempt))]() mutable {
            if (first) {
                auto operation = std::move(*first);
                first.reset();
                return operation;
            }
            return std::invoke(factory);
        },
        executor, policy);
}

} // namespace bidi::resilience

// Legacy compatibility alias
namespace bidi {
namespace helpers = resilience;
} // namespace bidi
