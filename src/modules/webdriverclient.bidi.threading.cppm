/**
 * @file webdriverclient.bidi.threading.cppm
 * @brief Threading and executor primitives used across the BiDi client.
 *
 * This small helper centralizes creation and lifecycle of executors used by
 * the project:
 * - an io_context dedicated to I/O and timers (1 thread by default),
 * - a CPU thread pool for heavy/parallelizable work (JSON parsing, transforms),
 * - a strand bound to the I/O context used to serialize WebSocket and session
 *   state transitions.
 *
 * Rationale and guiding rules:
 * - Strand-only for WebSocket/session state: using a strand removes the need
 *   for mutexes on the hot path and ensures a single `async_read` and a
 *   single `async_write` active at a time (Beast best practice).
 * - No busy-wait: all waiting is performed by kernel primitives exposed via
 *   Boost.Asio (epoll/kevent/IOCP). Handlers must not perform blocking waits on
 *   the strand or the io_context threads.
 * - Use `post_ws`, `post_io`, `post_cpu` to schedule work; avoid creating raw
 *   detached threads. This keeps shutdown deterministic and testable.
 */

export module webdriverclient.bidi.threading;

import std;
export import webdriverclient.deps.boost;
import webdriverclient.logging;

// These friends also have declarations in the global module.
extern "C++" {
namespace bidi {
class AutomationSession;
namespace core {
class ThreadedBiDiSession;
}
} // namespace bidi
}

export namespace bidi::core {

class ThreadingContext {
  public:
    // NOTE FOR CONTRIBUTORS:
    // This component relies on real OS thread primitives and kernel wait
    // primitives (io_context, thread_pool, steady_timer and std::jthread).
    // Design rules to follow when integrating with ThreadingContext:
    // - Use `post_io`, `post_cpu` and `post_ws` to schedule work instead of
    //   creating raw threads or performing blocking waits inside handlers.
    // - Do not call blocking primitives (e.g. future.get(), promise wait,
    //   blocking I/O) from code that runs on `ws_strand_` or inside the
    //   io_context threads; prefer the awaitable/callback variants.
    // - Timers created via `make_timer` are tied to the strand and use
    //   kernel-native wait facilities (no busy-wait). Cancel timers to
    //   interrupt waits.
    // - This class is intended to provide native suspension primitives;
    //   callers must preserve the strand/serialisation guarantees and avoid
    //   blocking the event loop thread.

    explicit ThreadingContext(
        std::size_t io_threads = 1,
        std::size_t cpu_threads = std::thread::hardware_concurrency());

    ~ThreadingContext();

    // Non-copyable, non-movable
    ThreadingContext(const ThreadingContext &) = delete;
    auto operator=(const ThreadingContext &) -> ThreadingContext & = delete;
    ThreadingContext(ThreadingContext &&) = delete;
    auto operator=(ThreadingContext &&) -> ThreadingContext & = delete;

    // Get executors for different workloads
    [[nodiscard]] auto get_io_executor() noexcept
        -> boost::asio::io_context::executor_type;

    [[nodiscard]] auto get_cpu_executor() noexcept
        -> boost::asio::thread_pool::executor_type;

    [[nodiscard]] auto get_ws_strand() noexcept
        -> boost::asio::strand<boost::asio::io_context::executor_type>;

    // Keep the executor alive until post returns, even if the handler runs
    // immediately on another thread and releases the ThreadingContext.
    template <typename CompletionToken> void post_io(CompletionToken &&token) {
        const auto state = state_;
        boost::asio::post(get_io_executor(),
                          std::forward<CompletionToken>(token));
    }

    template <typename CompletionToken> void post_cpu(CompletionToken &&token) {
        const auto state = state_;
        boost::asio::post(get_cpu_executor(),
                          std::forward<CompletionToken>(token));
    }

    template <typename CompletionToken> void post_ws(CompletionToken &&token) {
        const auto state = state_;
        boost::asio::post(get_ws_strand(),
                          std::forward<CompletionToken>(token));
    }

    // Create timers (native timeout via kernel)
    [[nodiscard]] auto make_timer(std::chrono::milliseconds duration)
        -> std::shared_ptr<boost::asio::steady_timer> {
        return std::make_shared<boost::asio::steady_timer>(get_ws_strand(),
                                                           duration);
    }

    // Stop and join the workers. Calls from a worker schedule the join on
    // the shutdown executor and return immediately.
    void stop();

  private:
    friend class ::bidi::AutomationSession;
    friend class ThreadedBiDiSession;
    [[nodiscard]] auto stopping_token() const noexcept -> std::stop_token;
    static auto shutdown_executor() -> boost::asio::thread_pool::executor_type;

    struct State;
    std::shared_ptr<State> state_;
};

} // namespace bidi::core

namespace bidi::core {

namespace net = boost::asio;

auto ThreadingContext::shutdown_executor() -> net::thread_pool::executor_type {
    struct ShutdownPool {
        net::thread_pool pool{1};

        ~ShutdownPool() { pool.join(); }
    };
    static ShutdownPool shutdown;
    return shutdown.pool.get_executor();
}

struct ThreadingContext::State {
    explicit State(std::size_t cpu_threads)
        : work(net::make_work_guard(io_context)), cpu_pool(cpu_threads),
          ws_strand(net::make_strand(io_context)) {}

    void start(std::size_t io_threads) {
        workers.reserve(io_threads);
        for (std::size_t i = 0; i < io_threads; ++i) {
            workers.emplace_back([this] { io_context.run(); });
        }
    }

    auto runs_on_worker() noexcept -> bool {
        return io_context.get_executor().running_in_this_thread() ||
               cpu_pool.get_executor().running_in_this_thread();
    }

    void stop() {
        std::call_once(stop_once, [this] {
            stopping.request_stop();
            work.reset();
            io_context.stop();
            for (auto &worker : workers) {
                worker.join();
            }

            cpu_pool.stop();
            cpu_pool.join();
        });
    }

    net::io_context io_context;
    net::executor_work_guard<net::io_context::executor_type> work;
    net::thread_pool cpu_pool;
    net::strand<net::io_context::executor_type> ws_strand;
    std::vector<std::jthread> workers;
    std::once_flag stop_once;
    std::stop_source stopping;
};

ThreadingContext::ThreadingContext(std::size_t io_threads,
                                   std::size_t cpu_threads)
    : state_(std::make_shared<State>(cpu_threads)) {
    try {
        (void)shutdown_executor();
        state_->start(io_threads);
    } catch (...) {
        state_->stop();
        throw;
    }
}

ThreadingContext::~ThreadingContext() {
    try {
        if (!state_->stopping.stop_requested()) {
            stop();
        }
    } catch (...) {
        logging::log_error("Could not stop threading context", {},
                           std::current_exception());
    }
}

auto ThreadingContext::get_io_executor() noexcept
    -> net::io_context::executor_type {
    return state_->io_context.get_executor();
}

auto ThreadingContext::get_cpu_executor() noexcept
    -> net::thread_pool::executor_type {
    return state_->cpu_pool.get_executor();
}

auto ThreadingContext::get_ws_strand() noexcept
    -> net::strand<net::io_context::executor_type> {
    return state_->ws_strand;
}

auto ThreadingContext::stopping_token() const noexcept -> std::stop_token {
    return state_->stopping.get_token();
}

void ThreadingContext::stop() {
    auto state = state_;
    if (state->runs_on_worker()) {
        net::post(shutdown_executor(),
                  [state = std::move(state)] { state->stop(); });
    } else {
        state->stop();
    }
}

} // namespace bidi::core
