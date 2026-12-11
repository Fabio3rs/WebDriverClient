/**
 * @file asyncx.hpp
 * @brief Executor-agnostic async primitives for cross-executor composition
 *
 * @section Architecture
 *
 * This library provides generic asynchronous primitives that work across
 * multiple executors and io_contexts. Unlike BiDi components that use
 * strand-based serialization within a single io_context, asyncx supports
 * cross-executor composition where operations can span different execution
 * contexts.
 *
 * @section Lazy_Evaluation
 *
 * **Lazy evaluation model:**
 *
 * - Operations are lazy: Async<T> objects are lightweight and do not start
 *   execution when created.
 * - Composition operators (.map, .and_then, .on_error, .timeout, .retry) build
 *   up a chain of transformations without executing anything.
 * - Terminal operations such as .finally(), co_await and completion-token
 *   calls materialize the chain.
 * - This design enables optimization (chain flattening) and clean error
 * handling.
 *
 * @section Synchronization
 *
 * **Why std::mutex instead of strand?**
 *
 * - asyncx::Async<T> is executor-agnostic and supports cross-executor
 * composition
 * - Operations may complete on different io_contexts (e.g., all(), race(),
 * zip())
 * - Strand serialization assumes single executor topology
 * - Mutex provides correct synchronization across arbitrary executors
 *
 * **Contrast with BiDi architecture:**
 *
 * - BiDi components: Single io_context + strand → no mutex needed
 * - asyncx library: Multi-executor composition → mutex required
 *
 * Both patterns are correct for their respective use cases.
 *
 * @section Performance
 *
 * Mutexes in asyncx have negligible overhead because:
 * - Critical sections are minimal (flag check + vector swap)
 * - Contention is rare (completion happens once)
 * - Lock-free fast path when already completed
 *
 * @see bidi::core::ThreadingContext for BiDi's strand-based architecture
 */
#pragma once
#include "ThreadPool.hpp"
#include <atomic>
#include <boost/asio.hpp>
#include <boost/asio/system_executor.hpp> // system_executor
#include <chrono>
#include <coroutine>
#include <exception>
#include <expected>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <source_location>
#include <stop_token>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#if __has_include(<boost/outcome.hpp>)
#include <boost/outcome.hpp>
#endif

namespace asyncx {
namespace net = boost::asio;
using EC = boost::system::error_code;

template <class T> class Async;

namespace detail {
template <class T>
auto observe_future(net::any_io_executor executor, std::future<T> future,
                    std::shared_ptr<net::thread_pool> pool,
                    std::source_location loc) -> Async<T>;
}

/**
 * @brief Shared state for async operations with cross-executor safety
 *
 * @tparam T Result value type (or void for no-value operations)
 *
 * This structure holds the shared state for Async<T> futures and provides
 * thread-safe access to completion state across multiple executors.
 *
 * @section Thread Safety
 *
 * All member access is protected by `mx` mutex because:
 * - Completion may occur on executor A (e.g., io_context thread 1)
 * - Continuation attachment may occur on executor B (e.g., io_context thread 2)
 * - No single strand can serialize access across different executors
 *
 * @section Design Rationale
 *
 * The mutex protects:
 * - `done` flag: Completion state checked from multiple threads
 * - `result` variant: May be written by completer, read by awaiter
 * - `conts` vector: Continuations attached from arbitrary contexts
 *
 * Lock-free alternative would require complex ABA handling and is not
 * worth the complexity for operations that complete once.
 *
 * @note This differs from BiDi's strand-based model where all state access
 *       occurs on a single strand within one io_context.
 */
template <class T> struct State {
    using Continuation = std::move_only_function<void(State &)>;
    net::any_io_executor ex; ///< Executor for posting continuations
    std::mutex mx;           ///< Protects done, result, conts (cross-executor)
    bool done{false};        ///< Completion flag
    // The stored result is read only after completion.
    std::variant<T, EC, std::exception_ptr> result{std::in_place_type<EC>};
    std::vector<Continuation> conts;
    std::move_only_function<void()> starter;
    std::stop_source stop_src; ///< Cooperative cancellation source
    std::source_location loc;  ///< Source location for diagnostics

    /**
     * @brief Construct shared state with executor
     * @param e Executor for posting continuations when operation completes
     */
    explicit State(net::any_io_executor exec) : ex(std::move(exec)) {}
    explicit State(net::any_io_executor exec, std::source_location where)
        : ex(std::move(exec)), loc(where) {}
};

/**
 * @brief Shared state specialization for void operations
 *
 * Identical to State<T> except result variant uses std::monostate
 * for successful completion (no value to return).
 *
 * @see State<T> for detailed thread-safety documentation
 */
template <> struct State<void> {
    using Continuation = std::move_only_function<void(State &)>;
    net::any_io_executor ex; ///< Executor for posting continuations
    std::mutex mx;           ///< Protects done, result, conts (cross-executor)
    bool done{false};        ///< Completion flag
    std::variant<EC, std::exception_ptr, std::monostate>
        result; ///< Error or monostate (success)
    std::vector<Continuation> conts;
    std::move_only_function<void()> starter;
    std::stop_source stop_src; ///< Cooperative cancellation source
    std::source_location loc;  ///< Source location for diagnostics

    /**
     * @brief Construct shared state with executor
     * @param e Executor for posting continuations when operation completes
     */
    explicit State(net::any_io_executor e) : ex(std::move(e)) {}
    explicit State(net::any_io_executor e, std::source_location where)
        : ex(std::move(e)), loc(where) {}
};

namespace detail {
template <class StateType>
void post_continuations(
    const std::shared_ptr<StateType> &state,
    std::vector<typename StateType::Continuation> continuations) {
    for (auto &continuation : continuations) {
        net::post(state->ex,
                  [state, continuation = std::move(continuation)]() mutable {
                      continuation(*state);
                  });
    }
}

template <class T, class Value>
void publish_value(const std::shared_ptr<State<T>> &state, Value &&value) {
    std::vector<typename State<T>::Continuation> continuations;
    {
        std::scoped_lock lock(state->mx);
        if (state->done) {
            return;
        }
        try {
            state->result.template emplace<T>(std::forward<Value>(value));
        } catch (...) {
            state->result.template emplace<std::exception_ptr>(
                std::current_exception());
        }
        state->done = true;
        continuations.swap(state->conts);
    }
    post_continuations(state, std::move(continuations));
}

template <class StateType, class Observer>
void attach(std::shared_ptr<StateType> state, Observer observe) {
    std::move_only_function<void()> starter;
    bool completed;
    {
        std::scoped_lock lock(state->mx);
        completed = state->done;
        if (!completed) {
            state->conts.emplace_back(
                [observe = std::move(observe)](StateType &ready) mutable {
                    observe(ready, false);
                });
            starter.swap(state->starter);
        }
    }
    if (starter) {
        starter();
    } else if (completed) {
        // The callback can release the last public handle to this state.
        observe(*state, true);
    }
}

using StopCallback = std::stop_callback<std::function<void()>>;

template <class Source, class Destination>
auto pipe_completion(Source source, Destination destination, auto handler) {
    auto stop = std::make_shared<StopCallback>(
        destination.get_stop_token(),
        [weak = source.weak()] { weak.try_request_stop(); });
    source.finally([destination, stop = std::move(stop),
                    handler = std::move(handler)](auto &&...args) mutable {
        try {
            handler(destination, std::forward<decltype(args)>(args)...);
        } catch (...) {
            destination.fail(std::current_exception());
        }
    });
}

template <class Destination>
void forward_failure(const Destination &destination, std::optional<EC> ec,
                     std::exception_ptr failure) {
    if (failure) {
        destination.fail(std::move(failure));
    } else {
        destination.fail(ec.value_or(net::error::operation_aborted));
    }
}

template <class Operation>
void forward_result(Operation source, Operation destination) {
    pipe_completion(
        std::move(source), destination, [](auto out, auto... completion) {
            if constexpr (std::is_void_v<typename Operation::value_type>) {
                auto [ec, failure] = std::tuple(std::move(completion)...);
                if (ec || failure) {
                    forward_failure(out, ec, failure);
                } else {
                    out.fulfill();
                }
            } else {
                auto [value, ec, failure] =
                    std::tuple(std::move(completion)...);
                if (value) {
                    out.fulfill(std::move(*value));
                } else {
                    forward_failure(out, ec, failure);
                }
            }
        });
}
template <class T, class F>
void observe_result(const std::shared_ptr<State<T>> &operation_state, F f) {
    attach(operation_state,
           [f = std::move(f)](State<T> &state, bool immediate) mutable {
               std::optional<T> value;
               std::optional<EC> ec;
               std::exception_ptr failure;
               try {
                   std::scoped_lock lock(state.mx);
                   if (auto *stored = std::get_if<T>(&state.result)) {
                       if constexpr (std::is_copy_constructible_v<T>) {
                           value.emplace(*stored);
                       } else {
                           value.emplace(std::move(*stored));
                       }
                   } else if (auto *error = std::get_if<EC>(&state.result)) {
                       ec = *error;
                   } else {
                       failure = std::get<std::exception_ptr>(state.result);
                   }
               } catch (...) {
                   // Failure to materialize the result belongs to this
                   // observer.
                   failure = std::current_exception();
               }
               std::invoke(f, immediate, std::move(value), ec, failure);
           });
}

template <class F>
void observe_result(const std::shared_ptr<State<void>> &operation_state, F f) {
    attach(operation_state,
           [f = std::move(f)](State<void> &state, bool immediate) mutable {
               if (const auto *ec = std::get_if<EC>(&state.result)) {
                   std::invoke(f, immediate, std::optional<EC>{*ec},
                               std::exception_ptr{});
               } else if (const auto *failure =
                              std::get_if<std::exception_ptr>(&state.result)) {
                   std::invoke(f, immediate, std::optional<EC>{}, *failure);
               } else {
                   std::invoke(f, immediate, std::optional<EC>{},
                               std::exception_ptr{});
               }
           });
}

template <class Handler>
void complete_token(Handler &handler, std::optional<EC> error,
                    const std::exception_ptr &failure) {
    const EC fallback = failure ? net::error::operation_aborted : EC{};
    std::move(handler)(error.value_or(fallback));
}

template <class Handler, class T>
void complete_token(Handler &handler, std::optional<T> &&value,
                    std::optional<EC> error, const std::exception_ptr &) {
    if (value && !error) {
        std::move(handler)(EC{}, std::move(*value));
    } else {
        std::move(handler)(error.value_or(net::error::operation_aborted), T{});
    }
}

template <bool ForwardResult = false, class T, class Weak, class Handler>
void attach_token_completion(const std::shared_ptr<State<T>> &state, Weak weak,
                             Handler handler) {
    auto source_executor = state->ex;
    auto executor = net::get_associated_executor(handler, source_executor);
    auto allocator = net::get_associated_allocator(handler);
    auto slot = net::get_associated_cancellation_slot(handler);
    if (slot.is_connected()) {
        slot.assign([weak = std::move(weak)](net::cancellation_type type) {
            if (type != net::cancellation_type::none) {
                weak.try_request_stop();
            }
        });
    }

    observe_result(state, [handler = std::move(handler), executor, allocator,
                           slot,
                           source_work = net::make_work_guard(source_executor),
                           handler_work = net::make_work_guard(executor)](
                              bool immediate, auto &&...result) mutable {
        auto completion =
            [handler = std::move(handler), slot, work = std::move(handler_work),
             ... result = std::forward<decltype(result)>(result)]() mutable {
                slot.clear();
                work.reset();
                if constexpr (ForwardResult) {
                    std::move(handler)(std::move(result)...);
                } else {
                    complete_token(handler, std::move(result)...);
                }
            };
        auto bound = net::bind_allocator(allocator, std::move(completion));
        source_work.reset();
        if (immediate) {
            net::post(executor, std::move(bound));
        } else {
            net::dispatch(executor, std::move(bound));
        }
    });
}

template <class T, class Weak, class CompletionToken>
auto initiate_result(std::shared_ptr<State<T>> state, Weak weak,
                     CompletionToken token) {
    using Signature = std::conditional_t<
        std::is_void_v<T>, void(std::optional<EC>, std::exception_ptr),
        void(std::optional<T>, std::optional<EC>, std::exception_ptr)>;
    auto initiation = [state = std::move(state),
                       weak = std::move(weak)](auto handler) mutable {
        attach_token_completion<true>(state, std::move(weak),
                                      std::move(handler));
    };
    return net::async_initiate<CompletionToken, Signature>(
        std::move(initiation), token);
}

template <class T>
inline constexpr auto unpack_result = [](auto &&...completion) -> T {
    auto result = std::forward_as_tuple(
        std::forward<decltype(completion)>(completion)...);
    constexpr auto error_index = std::is_void_v<T> ? 0 : 1;
    if (const auto &failure = std::get<error_index + 1>(result)) {
        std::rethrow_exception(failure);
    }
    if (const auto &error = std::get<error_index>(result); error && *error) {
        throw boost::system::system_error(*error);
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(std::get<0>(result)).value();
    }
};

template <class T, class Weak, class Executor = net::any_io_executor>
auto await_result(std::shared_ptr<State<T>> state, Weak weak,
                  net::use_awaitable_t<Executor> token = {})
    -> net::awaitable<T, Executor> {
    auto result =
        co_await initiate_result(std::move(state), std::move(weak), token);
    if constexpr (std::is_void_v<T>) {
        std::apply(unpack_result<T>, std::move(result));
    } else {
        co_return std::apply(unpack_result<T>, std::move(result));
    }
}

template <class T>
auto discard_result(net::awaitable<T> result) -> net::awaitable<void> {
    static_cast<void>(co_await std::move(result));
}

} // namespace detail

/**
 * @brief Executor-agnostic async operation with lazy evaluation
 *
 * @tparam T Result type (or void for side-effect operations)
 *
 * Async<T> represents a lazy asynchronous operation that can be composed
 * across multiple executors and io_contexts. Operations are only materialized
 * when a terminal operator is invoked (.finally, co_await, operator()).
 *
 * @section Cross-Executor Safety
 *
 * Unlike BiDi components that serialize state via strand within a single
 * io_context, Async<T> uses std::mutex for shared state protection because:
 *
 * - Operations can span multiple io_contexts (e.g., all(), race(), zip())
 * - Completion may occur on executor A while continuation attaches on executor
 * B
 * - No assumption about executor topology (may be different io_services
 * entirely)
 *
 * @section Usage Examples
 *
 * @code
 * // Single executor (similar to BiDi usage)
 * auto result = co_await Async<int>::make(my_executor)
 *     .map([](int x) { return x * 2; })
 *     .and_then([](int x) { return fetch_data(x); });
 *
 * // Cross-executor composition (requires mutex synchronization)
 * auto combined = asyncx::zip(
 *     Async<int>::make(executor_A),  // May complete on io_context A
 *     Async<std::string>::make(executor_B)  // May complete on io_context B
 * );
 * @endcode
 *
 * Copies of an Async share the operation's start and completion state.
 *
 * @see State<T> for mutex synchronization details
 * @see bidi::core::ThreadingContext for strand-based alternative (single
 * executor)
 */
template <class T = void> class Async {
    template <class U>
    friend auto as_expected(Async<U> op)
        -> net::awaitable<std::expected<U, EC>>;

    std::shared_ptr<State<T>> st_;
    explicit Async(std::shared_ptr<State<T>> st) : st_(std::move(st)) {}

  public:
    using value_type = T;

    /// @brief Default constructor creates invalid async (use make() instead)
    Async() = default;

    /**
     * @brief Factory method to create Async with associated executor
     * @param ex Executor for posting continuations when operation completes
     * @return New Async<T> with shared state allocated on heap
     */
    static auto make(net::any_io_executor ex,
                     std::source_location loc = std::source_location::current())
        -> Async<T> {
        return Async<T>(std::make_shared<State<T>>(ex, loc));
    }

    /// Create an operation whose producer starts on first terminal use.
    template <class Initiator>
    static auto
    defer(net::any_io_executor executor, Initiator init,
          std::source_location loc = std::source_location::current()) -> Async {
        auto operation = make(std::move(executor), loc);
        operation.st_->starter = [weak = std::weak_ptr(operation.st_),
                                  init = std::move(init)]() mutable {
            if (auto state = weak.lock()) {
                Async result(std::move(state));
                try {
                    std::invoke(init, result);
                } catch (...) {
                    result.fail(std::current_exception());
                }
            }
        };
        return operation;
    }

    [[nodiscard]] auto get_executor() const -> net::any_io_executor {
        return st_->ex;
    }

    [[nodiscard]] auto get_stop_token() const -> std::stop_token {
        return st_->stop_src.get_token();
    }

    void request_stop() { st_->stop_src.request_stop(); }

    /**
     * @brief Notes on cancellation and stop_token
     *
     * Cancellation is cooperative: callers may invoke `request_stop()` or use
     * the `stop_token` returned by `get_stop_token()` to observe cancellation.
     * The library posts cancellation requests and it's the responsibility of
     * producers to honor the stop token. This design keeps the Async primitive
     * lightweight and allows different producers to implement their own
     * cancellation semantics.
     */

    using type = T;

    // Implicit conversion to boost::asio::awaitable<void>
    operator net::awaitable<void>() const {
        return detail::discard_result((*this)());
    }

    // Implicit conversion to boost::asio::awaitable<T>
    operator net::awaitable<T>() const {
        auto self = *this;
        return (self)();
    }

    /**
     * @note The returned awaitables own the shared state and can outlive
     * the Async handle.
     */

    void cancel() { st_->stop_src.request_stop(); }

    auto as_boost_future() { return (*this)(boost::asio::use_future); }

    auto get() { return as_boost_future().get(); }

    using signature_t =
        std::conditional_t<std::is_void_v<T>, void(boost::system::error_code),
                           void(boost::system::error_code, T)>;

    template <class Executor>
    auto operator()(net::use_awaitable_t<Executor> token) const
        -> net::awaitable<T, Executor> {
        return detail::await_result(st_, weak(), token);
    }

    template <class Allocator>
    auto operator()(net::use_future_t<Allocator> token) const
        -> std::future<T> {
        return detail::initiate_result(st_, weak(),
                                       token(detail::unpack_result<T>));
    }

#if defined(BOOST_ASIO_HAS_CONCEPTS)
    template <boost::asio::completion_token_for<signature_t> CompletionToken>
#else
    template <BOOST_ASIO_COMPLETION_TOKEN_FOR(signature_t) CompletionToken>
#endif
    auto operator()(CompletionToken token) const {
        auto initiation = [self = *this](auto &&handler) {
            detail::attach_token_completion(
                self.st_, self.weak(),
                std::forward<decltype(handler)>(handler));
        };
        return boost::asio::async_initiate<CompletionToken, signature_t>(
            initiation, token);
    }

    /**
     * @brief Adapt Async<T> into a Boost.Asio awaitable
     *
     * This adapter converts a lazy `Async<T>` into a
     * `boost::asio::awaitable<T>` so callers can `co_await` the operation
     * inside a Boost.Asio coroutine. It uses the CompletionToken path
     * (`use_awaitable`) internally to materialize the operation.
     *
     * Behavior:
     * - Success: the awaitable returns the contained value (or returns
     *   normally for `void`).
     * - Failure with stored exception: if the shared state holds a
     *   `std::exception_ptr` (for example a domain exception like
     *   `ScriptEvaluateException`), the adapter will rethrow that exception
     *   so the awaiting coroutine receives the original, typed exception.
     * - Failure without stored exception: if a `boost::system::system_error`
     *   occurred (e.g. transport or cancellation error) it will be propagated
     *   unchanged.
     *
     * The explicit use_awaitable and use_future tokens also preserve
     * exceptions. Direct co_await uses Asio's error_code completion signature,
     * which reports a stored exception as operation_aborted.
     *
     * Note: producers may call `fail(std::exception_ptr)` to record domain
     * exceptions. This adapter ensures those exceptions are preserved for
     * `co_await` consumers rather than being masked as a generic
     * `system_error`.
     *
     * @throws Any exception stored in the Async's state (rethrows the
     *         original exception type) or `boost::system::system_error`
     *         for transport/cancellation errors.
     *
     * Usage patterns:
     *
     * **Pattern 1 (Preferred): Direct co_await on temporaries**
     * @code
     * auto result = co_await client->navigate(ctx, url)();
     * @endcode
     *
     * **Pattern 2: Parallel composition (when needed)**
     * @code
     * // Launch multiple operations, await later
     * auto task1 = client->operation1();  // Start async op 1
     * auto task2 = client->operation2();  // Start async op 2
     *
     * // ... do other work ...
     *
     * // Await results (requires () or std::move for lvalues)
     * auto result1 = co_await task1();  // Convert lvalue to awaitable
     * auto result2 = co_await std::move(task2);  // Or use std::move
     * @endcode
     *
     * **Pattern 3: Exception handling**
     * @code
     * try {
     *   auto value = co_await client->evaluate(expr, ctx);
     * } catch (const ScriptEvaluateException& e) {
     *   // Domain-specific exceptions preserved
     *   std::cerr << e.reason << ", line " << e.line_number << "\n";
     * } catch (const boost::system::system_error& se) {
     *   // Transport/timeout errors
     *   std::cerr << se.what() << "\n";
     * }
     * @endcode
     */
    auto operator()() const -> net::awaitable<T> {
        return detail::await_result(st_, weak());
    }

    template <class Fn>
    auto on_error(Fn fn,
                  std::source_location loc = std::source_location::current())
        -> Async<T> {
        return defer(
            st_->ex,
            [source = *this, fn = std::move(fn)](Async out) mutable {
                detail::pipe_completion(
                    source, out,
                    [fn = std::move(fn)](Async result, std::optional<T> value,
                                         std::optional<EC> ec,
                                         std::exception_ptr failure) {
                        if (value) {
                            result.fulfill(std::move(*value));
                            return;
                        }
                        if (ec) {
                            try {
                                std::invoke(fn, *ec);
                            } catch (...) {
                            }
                        }
                        detail::forward_failure(result, ec, failure);
                    });
            },
            loc);
    }

    // --- complete success/error (now const) ---
    void fulfill(T v) const {
        assert(st_ != nullptr);
        detail::publish_value(st_, std::move(v));
    }

    void fail(EC ec) const {
        std::vector<typename State<T>::Continuation> cs;
        {
            std::scoped_lock lk(st_->mx);
            if (st_->done) {
                return;
            }
            st_->done = true;
            st_->result = ec;
            cs.swap(st_->conts);
        }
        // See note in fulfill(): post continuations to preserve executor
        // affinity and avoid surprising inline invocation of user handlers.
        detail::post_continuations(st_, std::move(cs));
    }

    void fail(std::exception_ptr eptr) const {
        std::vector<typename State<T>::Continuation> cs;
        {
            std::scoped_lock lk(st_->mx);
            if (st_->done) {
                return;
            }
            st_->done = true;
            st_->result = eptr;
            cs.swap(st_->conts);
        }
        // Rethrow semantics: producers store exception_ptr here. Consumers
        // expecting typed domain exceptions will receive the original type
        // when awaiting.
        detail::post_continuations(st_, std::move(cs));
    }

    using MapArgument =
        std::conditional_t<std::is_copy_constructible_v<T>, const T &, T &&>;

    template <class F>
    auto map(F f, std::source_location loc = std::source_location::current())
        -> Async<std::invoke_result_t<F, MapArgument>> {
        using U = std::invoke_result_t<F, MapArgument>;
        return Async<U>::defer(
            st_->ex,
            [source = *this, f = std::move(f)](Async<U> out) mutable {
                detail::pipe_completion(
                    source, out,
                    [f = std::move(f)](Async<U> result, std::optional<T> value,
                                       std::optional<EC> ec,
                                       std::exception_ptr failure) mutable {
                        if (!value) {
                            detail::forward_failure(result, ec, failure);
                        } else if constexpr (std::is_void_v<U>) {
                            std::invoke(f, static_cast<MapArgument>(*value));
                            result.fulfill();
                        } else {
                            result.fulfill(std::invoke(
                                f, static_cast<MapArgument>(*value)));
                        }
                    });
            },
            loc);
    }

    template <class F>
    auto and_then(F f,
                  std::source_location loc = std::source_location::current())
        -> std::invoke_result_t<F, T &&> {
        using R = std::invoke_result_t<F, T &&>;
        return R::defer(
            st_->ex,
            [source = *this, f = std::move(f)](R out) mutable {
                detail::pipe_completion(
                    source, out,
                    [f = std::move(f)](R result, std::optional<T> value,
                                       std::optional<EC> ec,
                                       std::exception_ptr failure) mutable {
                        if (!value) {
                            detail::forward_failure(result, ec, failure);
                        } else if (result.get_stop_token().stop_requested()) {
                            result.fail(EC(net::error::operation_aborted));
                        } else {
                            detail::forward_result(
                                std::invoke(f, std::move(*value)), result);
                        }
                    });
            },
            loc);
    }

    template <class F>
    auto recover(F f,
                 std::source_location loc = std::source_location::current())
        -> Async {
        return defer(
            st_->ex,
            [source = *this, f = std::move(f)](Async out) mutable {
                detail::pipe_completion(
                    source, out,
                    [f = std::move(f)](Async result, std::optional<T> value,
                                       std::optional<EC> ec,
                                       std::exception_ptr) mutable {
                        if (value) {
                            result.fulfill(std::move(*value));
                        } else {
                            result.fulfill(std::invoke(f, ec.value_or(EC{})));
                        }
                    });
            },
            loc);
    }

    template <class F>
    void finally(F f, const std::source_location & =
                          std::source_location::current()) const {
        detail::observe_result(
            st_, [f = std::move(f)](bool, auto &&...result) mutable {
                std::invoke(f, std::forward<decltype(result)>(result)...);
            });
    }

    auto await(const std::source_location & = std::source_location::current())
        -> Async & {
        detail::attach(st_, [](State<T> &, bool) {});
        return *this;
    }

    template <class F>
    void await_error(F f, const std::source_location &loc =
                              std::source_location::current()) const {
        finally(
            [f = std::move(f)](auto, auto ec, auto) mutable {
                if (ec) {
                    std::invoke(f, *ec);
                }
            },
            loc);
    }

    // The result reference is valid during the callback invocation.
    template <class F>
    void await(F f, const std::source_location &loc =
                        std::source_location::current()) const {
        finally(
            [f = std::move(f)](std::optional<T> result, auto ec,
                               auto failure) mutable {
                std::optional<std::reference_wrapper<T>> value;
                if (result) {
                    value.emplace(*result);
                }
                std::invoke(f, std::move(value), ec, failure);
            },
            loc);
    }

    // Lightweight non-owning handle to the shared state. Use this in
    // callbacks (e.g. stop callbacks) to avoid creating ownership cycles.
    struct Weak {
        std::weak_ptr<State<T>> wst;
        explicit Weak(std::weak_ptr<State<T>> w) : wst(std::move(w)) {}
        void try_request_stop() const noexcept {
            if (auto s = wst.lock()) {
                s->stop_src.request_stop();
            }
        }
        void try_fail(const EC &ec) const noexcept {
            if (auto s = wst.lock()) {
                std::vector<typename State<T>::Continuation> cs;
                {
                    std::scoped_lock lk(s->mx);
                    if (s->done) {
                        return;
                    }
                    s->done = true;
                    s->result = ec;
                    cs.swap(s->conts);
                }
                detail::post_continuations(s, std::move(cs));
            }
        }

        // remove all continuations without completing (used by timeout)
        void try_abandon() const noexcept {
            if (auto s = wst.lock()) {
                std::scoped_lock lk(s->mx);
                s->conts.clear();
            }
        }

        // try_fail overload for exception_ptr (non-void T)
        void try_fail(std::exception_ptr ep) const noexcept {
            if (auto s = wst.lock()) {
                std::vector<typename State<T>::Continuation> cs;
                {
                    std::scoped_lock lk(s->mx);
                    if (s->done) {
                        return;
                    }
                    s->done = true;
                    s->result = ep;
                    cs.swap(s->conts);
                }
                detail::post_continuations(s, std::move(cs));
            }
        }

        // try_fulfill for non-void T
        template <typename U = T>
        std::enable_if_t<!std::is_void_v<U>, void>
        try_fulfill(const T &v) const noexcept {
            publish(v);
        }

        // rvalue overload to avoid copy when possible
        template <typename U = T>
        std::enable_if_t<!std::is_void_v<U>, void>
        try_fulfill(T &&v) const noexcept {
            publish(std::move(v));
        }

        // try_fulfill for void
        template <typename U = T>
        std::enable_if_t<std::is_void_v<U>, void> try_fulfill() const noexcept {
            if (auto s = wst.lock()) {
                std::vector<typename State<T>::Continuation> cs;
                {
                    std::scoped_lock lk(s->mx);
                    if (s->done) {
                        return;
                    }
                    s->done = true;
                    s->result = std::monostate{};
                    cs.swap(s->conts);
                }
                detail::post_continuations(s, std::move(cs));
            }
        }

      private:
        template <class Value> void publish(Value &&value) const noexcept {
            try {
                if (auto state = wst.lock()) {
                    detail::publish_value(state, std::forward<Value>(value));
                }
            } catch (...) {
                // The weak handle cannot report an executor submission failure.
            }
        }
    };

    auto weak() const noexcept -> Weak {
        return Weak{std::weak_ptr<State<T>>(st_)};
    }

    void release() noexcept { st_ = {}; }

  public:
    // ---------- factories ----------
    template <class U>
    static auto
    from_future(net::any_io_executor ex, std::future<U> fut,
                const std::shared_ptr<boost::asio::thread_pool> &pool = nullptr,
                std::source_location loc = std::source_location::current())
        -> Async<U> {
        return detail::observe_future(std::move(ex), std::move(fut), pool, loc);
    }

    template <class Initiator>
    static auto
    from_callback(net::any_io_executor ex, Initiator init,
                  std::source_location loc = std::source_location::current())
        -> Async<T> {
        return defer(
            ex,
            [init = std::move(init)](Async a) mutable {
                std::invoke(
                    init,
                    [a](EC ec, T value) {
                        if (ec) {
                            a.fail(ec);
                        } else {
                            a.fulfill(std::move(value));
                        }
                    },
                    a.get_stop_token());
            },
            loc);
    }
};

// ---------- Async<void> ----------
template <> class Async<void> {
    template <class U>
    friend auto as_expected(Async<U> op)
        -> net::awaitable<std::expected<U, EC>>;

    std::shared_ptr<State<void>> st_;
    explicit Async(std::shared_ptr<State<void>> st) : st_(std::move(st)) {}

  public:
    using value_type = void;

    static auto make(const net::any_io_executor &ex,
                     std::source_location loc = std::source_location::current())
        -> Async<void> {
        return Async<void>(std::make_shared<State<void>>(ex, loc));
    }

    /// Create an operation whose producer starts on first terminal use.
    template <class Initiator>
    static auto
    defer(net::any_io_executor executor, Initiator init,
          std::source_location loc = std::source_location::current()) -> Async {
        auto operation = make(std::move(executor), loc);
        operation.st_->starter = [weak = std::weak_ptr(operation.st_),
                                  init = std::move(init)]() mutable {
            if (auto state = weak.lock()) {
                Async result(std::move(state));
                try {
                    std::invoke(init, result);
                } catch (...) {
                    result.fail(std::current_exception());
                }
            }
        };
        return operation;
    }

    [[nodiscard]] auto get_executor() const -> net::any_io_executor {
        return st_->ex;
    }

    [[nodiscard]] auto get_stop_token() const -> std::stop_token {
        return st_->stop_src.get_token();
    }

    void request_stop() { st_->stop_src.request_stop(); }

    void fulfill() const {
        std::vector<typename State<void>::Continuation> cs;
        {
            std::scoped_lock lk(st_->mx);
            if (st_->done) {
                return;
            }
            st_->done = true;
            st_->result = std::monostate{};
            cs.swap(st_->conts);
        }
        detail::post_continuations(st_, std::move(cs));
    }

    void fail(EC ec) const {
        std::vector<typename State<void>::Continuation> cs;
        {
            std::scoped_lock lk(st_->mx);
            if (st_->done) {
                return;
            }
            st_->done = true;
            st_->result = ec;
            cs.swap(st_->conts);
        }
        detail::post_continuations(st_, std::move(cs));
    }

    void fail(const std::exception_ptr &ep) const {
        std::vector<typename State<void>::Continuation> cs;
        {
            std::scoped_lock lk(st_->mx);
            if (st_->done) {
                return;
            }
            st_->done = true;
            st_->result = ep;
            cs.swap(st_->conts);
        }
        detail::post_continuations(st_, std::move(cs));
    }

    // Lightweight non-owning handle to the shared state for void
    // specialization.
    struct Weak {
        std::weak_ptr<State<void>> wst;
        explicit Weak(std::weak_ptr<State<void>> w) : wst(std::move(w)) {}
        void try_request_stop() const noexcept {
            if (auto s = wst.lock()) {
                s->stop_src.request_stop();
            }
        }
        void try_fail(const EC &ec) const noexcept {
            try {
                if (auto s = wst.lock()) {
                    std::vector<typename State<void>::Continuation> cs;
                    {
                        std::scoped_lock lk(s->mx);
                        if (s->done) {
                            return;
                        }
                        s->done = true;
                        s->result = ec;
                        cs.swap(s->conts);
                    }
                    detail::post_continuations(s, std::move(cs));
                }
            } catch (...) { // NOLINT
                // EXCEPTION SAFETY FIX: Silently ignore exceptions in noexcept
                // context. This is a "best-effort" operation (Weak handle), so
                // if allocation or posting fails, there's no owner to notify
                // anyway.
            }
        }
        // remove all continuations without completing (used by timeout)
        void try_abandon() const noexcept {
            try {
                if (auto s = wst.lock()) {
                    std::scoped_lock lk(s->mx);
                    s->conts.clear();
                }
            } catch (...) { // NOLINT
            }
        }
        // try_fail overload for exception_ptr (void specialization)
        void try_fail(const std::exception_ptr &ep) const noexcept {
            try {
                if (auto s = wst.lock()) {
                    std::vector<typename State<void>::Continuation> cs;
                    {
                        std::scoped_lock lk(s->mx);
                        if (s->done) {
                            return;
                        }
                        s->done = true;
                        s->result = ep;
                        cs.swap(s->conts);
                    }
                    detail::post_continuations(s, std::move(cs));
                }
            } catch (...) { // NOLINT
                // Best-effort ignore
            }
        }
        void try_fulfill() const noexcept {
            try {
                if (auto s = wst.lock()) {
                    std::vector<typename State<void>::Continuation> cs;
                    {
                        std::scoped_lock lk(s->mx);
                        if (s->done) {
                            return;
                        }
                        s->done = true;
                        s->result = std::monostate{};
                        cs.swap(s->conts);
                    }
                    detail::post_continuations(s, std::move(cs));
                }
            } catch (...) { // NOLINT
                // EXCEPTION SAFETY FIX: Silently ignore exceptions in noexcept
                // context. This is a "best-effort" operation (Weak handle), so
                // if allocation or posting fails, there's no owner to notify
                // anyway.
            }
        }
    };

    [[nodiscard]] auto weak() const noexcept -> Weak {
        return Weak{std::weak_ptr<State<void>>(st_)};
    }

    using signature_t = void(boost::system::error_code);

    template <class Executor>
    auto operator()(net::use_awaitable_t<Executor> token) const
        -> net::awaitable<void, Executor> {
        return detail::await_result(st_, weak(), token);
    }

    template <class Allocator>
    auto operator()(net::use_future_t<Allocator> token) const
        -> std::future<void> {
        return detail::initiate_result(st_, weak(),
                                       token(detail::unpack_result<void>));
    }

#if defined(BOOST_ASIO_HAS_CONCEPTS)
    template <boost::asio::completion_token_for<signature_t> CompletionToken>
#else
    template <BOOST_ASIO_COMPLETION_TOKEN_FOR(signature_t) CompletionToken>
#endif
    auto operator()(CompletionToken token) const {
        auto initiation = [self = *this](auto &&handler) {
            detail::attach_token_completion(
                self.st_, self.weak(),
                std::forward<decltype(handler)>(handler));
        };
        return boost::asio::async_initiate<CompletionToken, signature_t>(
            initiation, token);
    }

    auto
    operator()(std::source_location = std::source_location::current()) const
        -> net::awaitable<void> {
        return detail::await_result(st_, weak());
    }

    template <class F>
    auto map(F f, std::source_location loc = std::source_location::current())
        -> Async<std::invoke_result_t<F>> {
        using U = std::invoke_result_t<F>;
        return Async<U>::defer(
            st_->ex,
            [source = *this, f = std::move(f)](Async<U> out) mutable {
                detail::pipe_completion(
                    source, out,
                    [f = std::move(f)](Async<U> result, std::optional<EC> ec,
                                       std::exception_ptr failure) mutable {
                        if (ec || failure) {
                            detail::forward_failure(result, ec, failure);
                        } else if constexpr (std::is_void_v<U>) {
                            std::invoke(f);
                            result.fulfill();
                        } else {
                            result.fulfill(std::invoke(f));
                        }
                    });
            },
            loc);
    }

    template <class F>
    auto and_then(F f,
                  std::source_location loc = std::source_location::current())
        -> std::invoke_result_t<F> {
        using R = std::invoke_result_t<F>;
        return R::defer(
            st_->ex,
            [source = *this, f = std::move(f)](R out) mutable {
                detail::pipe_completion(
                    source, out,
                    [f = std::move(f)](R result, std::optional<EC> ec,
                                       std::exception_ptr failure) mutable {
                        if (ec || failure) {
                            detail::forward_failure(result, ec, failure);
                        } else if (result.get_stop_token().stop_requested()) {
                            result.fail(EC(net::error::operation_aborted));
                        } else {
                            detail::forward_result(std::invoke(f), result);
                        }
                    });
            },
            loc);
    }

    template <class F>
    auto recover(F f,
                 std::source_location loc = std::source_location::current())
        -> Async {
        return defer(
            st_->ex,
            [source = *this, f = std::move(f)](Async out) mutable {
                detail::pipe_completion(
                    source, out,
                    [f = std::move(f)](Async result, std::optional<EC> ec,
                                       std::exception_ptr failure) mutable {
                        if (ec || failure) {
                            std::invoke(f);
                        }
                        result.fulfill();
                    });
            },
            loc);
    }

    template <class F>
    void finally(F f, const std::source_location & =
                          std::source_location::current()) const {
        detail::observe_result(
            st_, [f = std::move(f)](bool, auto &&...result) mutable {
                std::invoke(f, std::forward<decltype(result)>(result)...);
            });
    }

    template <class U>
    static auto
    from_future(net::any_io_executor ex, std::future<U> future,
                const std::shared_ptr<net::thread_pool> &pool = nullptr,
                std::source_location loc = std::source_location::current())
        -> Async<U> {
        return detail::observe_future(std::move(ex), std::move(future), pool,
                                      loc);
    }

    template <class Initiator>
    static auto
    from_callback(const net::any_io_executor &ex, Initiator init,
                  std::source_location loc = std::source_location::current())
        -> Async<void> {
        return defer(
            ex,
            [init = std::move(init)](Async a) mutable {
                std::invoke(
                    init,
                    [a](EC ec) {
                        if (ec) {
                            a.fail(ec);
                        } else {
                            a.fulfill();
                        }
                    },
                    a.get_stop_token());
            },
            loc);
    }
};

namespace detail {
void release_on_blocking_pool(auto resource) noexcept {
    try {
        net::post(webdriver::global_thread_pool(),
                  [resource = std::move(resource)] { (void)resource; });
    } catch (...) {
        // Ownership still releases the resource if posting fails.
    }
}

inline auto defer_pool_release(std::shared_ptr<net::thread_pool> pool)
    -> std::shared_ptr<net::thread_pool> {
    if (!pool) {
        return {};
    }
    auto *executor_pool = pool.get();
    return {executor_pool,
            [owner = std::move(pool)](net::thread_pool *) mutable {
                // The last owner can release on the injected pool's own worker.
                release_on_blocking_pool(std::move(owner));
            }};
}

template <class T> struct FutureInput {
    std::future<T> future;
    std::shared_ptr<net::thread_pool> pool;

    static void dispose(FutureInput *input) noexcept {
        std::unique_ptr<FutureInput> owner(input);
        // The last reference to a running std::async future can wait.
        try {
            if (input->future.valid() &&
                input->future.wait_for(std::chrono::seconds(0)) ==
                    std::future_status::timeout) {
                release_on_blocking_pool(std::move(owner));
            }
        } catch (...) {
            // The owner still releases the inputs if readiness cannot be read.
        }
    }
};

template <class T> struct FutureCompletion {
    struct Target {
        Async<T> result;
        net::executor_work_guard<net::any_io_executor> work;
        std::shared_ptr<net::thread_pool> pool;
    };

    FutureCompletion(Async<T> result, std::shared_ptr<net::thread_pool> pool)
        : target(Target{result, net::make_work_guard(result.get_executor()),
                        std::move(pool)}) {}

    auto take() -> std::optional<Target> {
        std::scoped_lock lock(mutex);
        return std::exchange(target, std::nullopt);
    }

  private:
    std::mutex mutex;
    std::optional<Target> target;
};

template <class T>
auto observe_future(net::any_io_executor executor, std::future<T> future,
                    std::shared_ptr<net::thread_pool> pool,
                    std::source_location loc) -> Async<T> {
    using Input = FutureInput<T>;
    auto input = std::unique_ptr<Input, decltype(&Input::dispose)>(
        new Input{std::move(future), defer_pool_release(std::move(pool))},
        &Input::dispose);
    return Async<T>::defer(
        std::move(executor),
        [input = std::move(input)](Async<T> result) mutable {
            const auto stop = result.get_stop_token();
            const EC cancelled =
                net::error::make_error_code(net::error::operation_aborted);
            if (stop.stop_requested()) {
                result.fail(cancelled);
                return;
            }

            auto injected_pool = std::exchange(input->pool, {});
            auto completion =
                std::make_shared<FutureCompletion<T>>(result, injected_pool);
            auto registration = std::make_shared<StopCallback>(
                stop, [weak = std::weak_ptr(completion), cancelled] {
                    if (auto active = weak.lock()) {
                        if (auto target = active->take()) {
                            target->result.fail(cancelled);
                        }
                    }
                });
            auto &workers = injected_pool ? *injected_pool
                                          : webdriver::global_thread_pool();
            net::post(
                workers, [input = std::move(input), stop,
                          completion = std::move(completion),
                          registration = std::move(registration)]() mutable {
                    (void)registration;
                    if (stop.stop_requested()) {
                        return;
                    }
                    auto deliver = [&](auto &&...values) {
                        if (auto target = completion->take()) {
                            try {
                                target->result.fulfill(
                                    std::forward<decltype(values)>(values)...);
                            } catch (...) {
                                target->result.fail(std::current_exception());
                            }
                        }
                    };
                    try {
                        if constexpr (std::is_void_v<T>) {
                            input->future.get();
                            deliver();
                        } else {
                            deliver(input->future.get());
                        }
                    } catch (const boost::system::system_error &error) {
                        if (auto target = completion->take()) {
                            target->result.fail(error.code());
                        }
                    } catch (...) {
                        if (auto target = completion->take()) {
                            target->result.fail(std::current_exception());
                        }
                    }
                });
        },
        loc);
}

template <class T> auto stop_group(const std::vector<Async<T>> &operations) {
    std::vector<typename Async<T>::Weak> weak;
    weak.reserve(operations.size());
    for (const auto &operation : operations) {
        weak.push_back(operation.weak());
    }
    return [weak = std::move(weak)] {
        for (const auto &operation : weak) {
            operation.try_request_stop();
        }
    };
}
} // namespace detail

template <class T>
auto all(net::any_io_executor ex, std::vector<Async<T>> operations,
         std::source_location loc = std::source_location::current())
    -> Async<std::vector<T>> {
    using Result = Async<std::vector<T>>;
    return Result::defer(
        ex,
        [operations = std::move(operations)](Result out) {
            if (operations.empty()) {
                out.fulfill({});
                return;
            }

            auto stop = detail::stop_group(operations);
            auto registration = std::make_shared<detail::StopCallback>(
                out.get_stop_token(), stop);
            auto values = std::make_shared<std::vector<std::optional<T>>>(
                operations.size());
            auto remaining =
                std::make_shared<std::atomic_size_t>(operations.size());
            for (std::size_t index = 0; index < operations.size(); ++index) {
                operations[index].finally(
                    [out, values, remaining, index, stop,
                     registration](std::optional<T> value, std::optional<EC> ec,
                                   std::exception_ptr failure) {
                        if (!value) {
                            stop();
                            detail::forward_failure(out, ec, failure);
                            return;
                        }
                        (*values)[index].emplace(std::move(*value));
                        if (--*remaining == 0) {
                            std::vector<T> result;
                            result.reserve(values->size());
                            for (auto &entry : *values) {
                                result.push_back(std::move(*entry));
                            }
                            out.fulfill(std::move(result));
                        }
                    });
            }
        },
        loc);
}

template <class T>
auto race(net::any_io_executor ex, std::vector<Async<T>> operations,
          std::source_location loc = std::source_location::current())
    -> Async<T> {
    return Async<T>::defer(
        ex,
        [operations = std::move(operations)](Async<T> out) {
            if (operations.empty()) {
                out.fail(EC(net::error::invalid_argument));
                return;
            }

            auto stop = detail::stop_group(operations);
            auto registration = std::make_shared<detail::StopCallback>(
                out.get_stop_token(), stop);
            auto done = std::make_shared<std::atomic_bool>(false);
            for (const auto &operation : operations) {
                operation.finally([out, done, stop,
                                   registration](std::optional<T> value,
                                                 std::optional<EC> ec,
                                                 std::exception_ptr failure) {
                    if (done->exchange(true)) {
                        return;
                    }
                    stop();
                    if (value) {
                        out.fulfill(std::move(*value));
                    } else {
                        detail::forward_failure(out, ec, failure);
                    }
                });
            }
        },
        loc);
}

template <class T, class Rep, class Per>
auto timeout(Async<T> operation, net::any_io_executor executor,
             std::chrono::duration<Rep, Per> duration,
             std::source_location loc = std::source_location::current())
    -> Async<T> {
    return Async<T>::defer(
        executor,
        [source = std::move(operation), duration](Async<T> out) {
            auto strand = net::make_strand(out.get_executor());
            auto timer = std::make_shared<net::steady_timer>(strand, duration);
            auto done = std::make_shared<std::atomic_bool>(false);
            auto weak = source.weak();
            timer->async_wait([out, weak, done, timer](EC ec) {
                if (!ec && !done->exchange(true)) {
                    weak.try_request_stop();
                    out.fail(EC(net::error::timed_out));
                }
            });

            auto stop = std::make_shared<detail::StopCallback>(
                out.get_stop_token(),
                [weak, strand, timer, result = out.weak(), done] {
                    weak.try_request_stop();
                    if (!done->exchange(true)) {
                        result.try_fail(EC(net::error::operation_aborted));
                        net::post(strand, [timer] { timer->cancel(); });
                    }
                });

            source.finally([out, strand, timer, done,
                            stop](auto... completion) {
                if (done->exchange(true)) {
                    return;
                }
                net::post(strand, [timer] { timer->cancel(); });
                if constexpr (std::is_void_v<T>) {
                    auto [ec, failure] = std::tuple(std::move(completion)...);
                    if (!ec && !failure) {
                        out.fulfill();
                    } else {
                        detail::forward_failure(out, ec, failure);
                    }
                } else {
                    auto [value, ec, failure] =
                        std::tuple(std::move(completion)...);
                    if (value) {
                        out.fulfill(std::move(*value));
                    } else {
                        detail::forward_failure(out, ec, failure);
                    }
                }
            });
        },
        loc);
}

inline auto value_on(const boost::asio::any_io_executor &ex,
                     std::source_location loc = std::source_location::current())
    -> Async<void> {
    auto a = Async<void>::make(ex, loc);
    a.fulfill();
    return a;
}

inline auto value(std::source_location loc = std::source_location::current())
    -> Async<void> {
    // Execute on the system_executor; this is immediate and does not block
    // the caller's io_context.
    auto a = Async<void>::make(boost::asio::system_executor{}, loc);
    a.fulfill();
    return a;
}

template <class T> struct timeout_async_future {
    Async<T> promise;
    Async<T> future;

    timeout_async_future(
        std::chrono::milliseconds timeval, net::any_io_executor ex,
        std::source_location loc = std::source_location::current())
        : promise(Async<T>::make(ex, loc)),
          future(timeout<T>(promise, ex, timeval, loc)) {}
};

template <class T>
auto make_promise_with_timeout(
    std::chrono::milliseconds timeout, net::any_io_executor ex,
    std::source_location loc = std::source_location::current())
    -> timeout_async_future<T> {
    return timeout_async_future<T>(timeout, ex, loc);
}

} // namespace asyncx

// =============================
// Pipe Operator Extension (asyncx)
// =============================
namespace asyncx {
template <class T> struct is_async : std::false_type {};
template <class T> struct is_async<Async<T>> : std::true_type {};
template <class T>
inline constexpr bool is_async_v = is_async<std::decay_t<T>>::value;

template <class F> struct Pipeable {
    F callable_fn;
    template <class AsyncLike>
        requires is_async_v<AsyncLike>
    auto operator()(AsyncLike async_value) const
        -> std::invoke_result_t<F, AsyncLike> {
        return std::invoke(callable_fn, std::move(async_value));
    }
};

template <class AsyncLike, class F>
    requires is_async_v<AsyncLike>
auto operator|(AsyncLike async_value, const Pipeable<F> &pipe_obj)
    -> decltype(pipe_obj(std::move(async_value))) {
    return pipe_obj(std::move(async_value));
}

template <class AsyncLike, class F>
    requires is_async_v<AsyncLike> && std::invocable<F, AsyncLike>
auto operator|(AsyncLike async_value, F &&fn_callable)
    -> decltype(std::invoke(std::forward<F>(fn_callable),
                            std::move(async_value))) {
    return std::invoke(std::forward<F>(fn_callable), std::move(async_value));
}

template <class F> auto map_p(F pipe_fn) {
    return Pipeable{[captured_fn = std::move(pipe_fn)](auto async_value) {
        return async_value.map(captured_fn);
    }};
}

template <class F> auto and_then_p(F pipe_fn) {
    return Pipeable{[captured_fn = std::move(pipe_fn)](auto async_value) {
        return async_value.and_then(captured_fn);
    }};
}

template <class F> auto recover_p(F pipe_fn) {
    return Pipeable{[captured_fn = std::move(pipe_fn)](auto async_value) {
        return async_value.recover(captured_fn);
    }};
}

template <class F> auto on_error_p(F pipe_fn) {
    return Pipeable{[captured_fn = std::move(pipe_fn)](auto async_value) {
        return async_value.on_error(captured_fn);
    }};
}

template <class Rep, class Per>
auto timeout_p(std::chrono::duration<Rep, Per> duration) {
    return Pipeable{[dur = duration](auto async_value) {
        using T = typename std::decay_t<decltype(async_value)>::value_type;
        auto executor = async_value.get_executor();
        return timeout<T>(std::move(async_value), executor, dur);
    }};
}

// Tap functor at namespace scope to allow member template operator()
template <class F> struct TapFunctorNS {
    F fn;
    template <class AsyncLike>
        requires is_async_v<AsyncLike>
    auto operator()(AsyncLike async_value) const {
        using T = typename std::decay_t<AsyncLike>::value_type;
        if constexpr (std::is_void_v<T>) {
            static_assert(
                std::is_invocable_v<F>,
                "tap for Async<void> requires callable with no arguments");
            return async_value.map([fn = fn]() -> void {
                static_assert(std::is_void_v<std::invoke_result_t<F>>,
                              "tap functor for Async<void> must return void");
                fn();
                return; // explicit
            });
        } else {
            static_assert(std::is_invocable_v<F, const T &>,
                          "tap requires callable accepting const T&");
            return async_value.map([fn = fn](const T &value_ref) -> T {
                fn(value_ref);    // side effect
                return value_ref; // explicit copy (or elided for trivially
                                  // copyable)
            });
        }
    }
};

template <class F> auto tap(F side_effect_fn) {
    return Pipeable{TapFunctorNS<F>{std::move(side_effect_fn)}};
}

template <class F> auto filter(F predicate) {
    return Pipeable{[pred = std::move(predicate)](auto async_value) {
        using T = typename std::decay_t<decltype(async_value)>::value_type;
        static_assert(!std::is_void_v<T>,
                      "filter not supported for Async<void>");
        return async_value.map([pred](const T &value_ref) -> std::optional<T> {
            return pred(value_ref) ? std::optional<T>(value_ref) : std::nullopt;
        });
    }};
}

template <class F> auto filter_map(F transform_fn) {
    return Pipeable{[captured_fn = std::move(transform_fn)](auto async_value) {
        using T = typename std::decay_t<decltype(async_value)>::value_type;
        static_assert(!std::is_void_v<T>,
                      "filter_map not supported for Async<void>");
        return async_value.map([captured_fn](const T &value_ref) {
            return captured_fn(value_ref);
        });
    }};
}

/**
 * @brief Combine two async operations into a tuple (cross-executor safe)
 *
 * @tparam T Type of first async operation
 * @tparam U Type of second async operation
 * @param first_async First operation (may complete on executor A)
 * @param second_async Second operation (may complete on executor B)
 * @return Async<std::tuple<T, U>> that completes when both operations finish
 *
 * @section Cross-Executor Synchronization
 *
 * **Why mutex in ZipState?**
 *
 * This combinator allows operations on different executors to coordinate:
 *
 * @code
 * auto op1 = fetch_from_database(db_executor);  // Completes on DB thread pool
 * auto op2 = fetch_from_network(io_executor);   // Completes on network
 * io_context auto combined = zip(op1, op2);  // Coordinates across executors
 * @endcode
 *
 * The mutex protects ZipState members because:
 * - `v1` may be written by completion on executor A
 * - `v2` may be written by completion on executor B
 * - Both completions check `done` flag and may write result simultaneously
 * - No single strand can serialize access across different executors
 *
 * @section Failure Semantics
 *
 * If either operation fails, the other is cancelled and the error propagates.
 *
 * @note For single-executor scenarios, BiDi components use strand instead.
 * @see State<T> for additional synchronization rationale
 */
template <class T, class U>
auto zip(Async<T> first_async, Async<U> second_async,
         std::source_location loc = std::source_location::current())
    -> Async<std::tuple<T, U>> {
    /**
     * @brief Shared state for zip coordination with cross-executor safety
     *
     * Mutex protects simultaneous writes from different executor contexts.
     */
    struct ZipState {
        std::mutex mx;       ///< Protects v1, v2, done (cross-executor)
        std::optional<T> v1; ///< Result from first operation
        std::optional<U> v2; ///< Result from second operation
        bool done = false;   ///< Completion flag
    };
    auto executor = first_async.get_executor();
    using Result = Async<std::tuple<T, U>>;
    return Result::defer(
        executor,
        [first = std::move(first_async),
         second = std::move(second_async)](Result out) {
            auto state = std::make_shared<ZipState>();
            auto cancel_pair = [first = first.weak(), second = second.weak()] {
                first.try_request_stop();
                second.try_request_stop();
            };
            auto stop = std::make_shared<detail::StopCallback>(
                out.get_stop_token(), cancel_pair);
            auto observe = [out, state, stop, cancel_pair](auto field) {
                return [out, state, stop, cancel_pair,
                        field](auto value, auto ec, auto failure) {
                    std::optional<std::tuple<T, U>> result;
                    {
                        std::scoped_lock lock(state->mx);
                        if (state->done) {
                            return;
                        }
                        if (value) {
                            (state.get()->*field).emplace(std::move(*value));
                            if (state->v1 && state->v2) {
                                result.emplace(std::move(*state->v1),
                                               std::move(*state->v2));
                            }
                        }
                        state->done = !value || result.has_value();
                    }
                    if (!value) {
                        cancel_pair();
                        detail::forward_failure(out, ec, failure);
                    } else if (result) {
                        out.fulfill(std::move(*result));
                    }
                };
            };
            first.finally(observe(&ZipState::v1));
            second.finally(observe(&ZipState::v2));
        },
        loc);
}

} // namespace asyncx
namespace asyncx {
template <class T> inline auto as_awaitable(Async<T> val) -> net::awaitable<T> {
    return val();
}
} // namespace asyncx

namespace asyncx {
// Preserve transport errors and map stored exceptions to operation_aborted.
template <class T>
inline auto as_expected(Async<T> op) -> net::awaitable<std::expected<T, EC>> {
    auto completion =
        co_await detail::initiate_result(op.st_, op.weak(), net::use_awaitable);
    constexpr auto error_index = std::is_void_v<T> ? 0 : 1;
    if (std::get<error_index + 1>(completion)) {
        co_return std::unexpected(
            net::error::make_error_code(net::error::operation_aborted));
    }
    if (const auto &error = std::get<error_index>(completion);
        error && *error) {
        co_return std::unexpected(*error);
    }
    if constexpr (std::is_void_v<T>) {
        co_return std::expected<void, EC>{};
    } else {
        auto &value = std::get<0>(completion);
        if (!value) {
            co_return std::unexpected(
                net::error::make_error_code(net::error::operation_aborted));
        }
        co_return std::expected<T, EC>{std::in_place, std::move(*value)};
    }
}

#if __has_include(<boost/outcome.hpp>)
#if defined(BOOST_OUTCOME_V2_NAMESPACE)
namespace outcome = BOOST_OUTCOME_V2_NAMESPACE;
// as_result: adapt Async<T> -> awaitable<outcome::result<T, EC>>
template <class T>
inline auto as_result(Async<T> op) -> net::awaitable<outcome::result<T, EC>> {
    auto result = co_await as_expected(std::move(op));
    if (!result) {
        co_return outcome::failure(result.error());
    }
    if constexpr (std::is_void_v<T>) {
        co_return outcome::success();
    } else {
        co_return outcome::success(std::move(result).value());
    }
}
#endif
#endif

} // namespace asyncx
