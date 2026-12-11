#include "bidi/logging.hpp"
#include "bidi/threading.hpp"

#include <mutex>
#include <vector>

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
