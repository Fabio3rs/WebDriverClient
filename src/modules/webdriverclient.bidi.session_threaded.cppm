export module webdriverclient.bidi.session_threaded;

import std;
export import webdriverclient.bidi.core;
export import webdriverclient.bidi.threading;
import webdriverclient.logging;

// The transport declares this adapter as a friend in the global module.
export extern "C++" {
    namespace bidi::core {

    // Adapts BiDiSession to a caller-provided I/O and CPU thread pool.
    class ThreadedBiDiSession
        : public std::enable_shared_from_this<ThreadedBiDiSession> {
      public:
        explicit ThreadedBiDiSession(
            std::shared_ptr<ThreadingContext> threading);
        ~ThreadedBiDiSession() noexcept;

        ThreadedBiDiSession(const ThreadedBiDiSession &) = delete;
        auto operator=(const ThreadedBiDiSession &)
            -> ThreadedBiDiSession & = delete;

        [[nodiscard]] auto async_connect(const std::string &ws_url)
            -> std::future<bool>;

        // The blocking adapter is for callers outside the I/O executor.
        [[nodiscard]] auto send_command_await(
            const std::string &method, const boost::json::object &params = {},
            std::chrono::milliseconds timeout = std::chrono::milliseconds{
                30000}) -> boost::json::object;

        [[nodiscard]] auto
        send_command_awaitable(std::string method,
                               boost::json::object params = {})
            -> net::awaitable<boost::json::object>;

        using EventHandler = std::function<void(const std::string &,
                                                const boost::json::object &)>;
        void subscribe_event(const std::string &method, EventHandler handler);

        void disconnect();

        struct Subscription {
            std::weak_ptr<ThreadedBiDiSession> session;
            std::string method;
            std::optional<std::string> context;
            bool active{false};

            void cancel() noexcept;
            void release() noexcept;
            ~Subscription() noexcept;

            Subscription() = default;
            Subscription(const Subscription &) = delete;
            auto operator=(const Subscription &) -> Subscription & = delete;
            Subscription(Subscription &&other) noexcept;
            auto operator=(Subscription &&other) noexcept -> Subscription &;

          private:
            friend class ThreadedBiDiSession;
            struct Registration;
            std::shared_ptr<Registration> registration_;
        };

        [[nodiscard]] auto subscribe(const std::string &method,
                                     const std::optional<std::string> &context,
                                     EventHandler handler) -> Subscription;

        [[nodiscard]] auto
        subscribe_many(const std::vector<std::string> &methods,
                       std::optional<std::vector<std::string>> contexts,
                       const EventHandler &handler)
            -> std::vector<Subscription>;

      private:
        static auto await_response(std::shared_ptr<ThreadedBiDiSession> self,
                                   std::string method,
                                   boost::json::object params)
            -> net::awaitable<boost::json::object>;
        auto on_cpu(EventHandler handler,
                    std::shared_ptr<std::atomic<bool>> enabled = {}) const
            -> BiDiSession::EventHandler;

        const std::shared_ptr<ThreadingContext> threading_;
        const std::shared_ptr<BiDiSession> core_;
        const std::shared_ptr<net::strand<net::thread_pool::executor_type>>
            callback_executor_;
        const std::shared_ptr<std::atomic<bool>> active_{
            std::make_shared<std::atomic<bool>>(true)};
    };

    } // namespace bidi::core
}

extern "C++" {
namespace bidi::core {
namespace {

auto unwrap(ParsedResponse response) -> boost::json::object {
    if (!response.is_success) {
        throw std::runtime_error(response.error_code_raw + ": " +
                                 response.error_message);
    }
    return std::move(response.result);
}

struct DisconnectLifetime {
    std::shared_ptr<ThreadingContext> context;
    std::optional<std::stop_callback<std::function<void()>>> on_stop;
};

} // namespace

struct ThreadedBiDiSession::Subscription::Registration {
    using Confirmation =
        asyncx::Async<std::shared_ptr<BiDiSession::Subscription>>;

    Registration(std::shared_ptr<std::atomic<bool>> enabled,
                 Confirmation::Weak confirmation)
        : enabled(std::move(enabled)), confirmation(std::move(confirmation)) {}

    std::shared_ptr<BiDiSession::Subscription> handle;
    const std::shared_ptr<std::atomic<bool>> enabled;
    const Confirmation::Weak confirmation;
    std::atomic<bool> detached{false};

    ~Registration() {
        if (handle && detached.load(std::memory_order_relaxed)) {
            handle->release();
        }
    }
};

ThreadedBiDiSession::ThreadedBiDiSession(
    std::shared_ptr<ThreadingContext> threading)
    : threading_(std::move(threading)),
      core_(std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(
          threading_->get_io_executor().context()))),
      callback_executor_(
          std::make_shared<net::strand<net::thread_pool::executor_type>>(
              net::make_strand(threading_->get_cpu_executor()))) {}

ThreadedBiDiSession::~ThreadedBiDiSession() noexcept {
    try {
        active_->store(false, std::memory_order_release);
        if (threading_->get_io_executor().context().stopped()) {
            return;
        }

        // Keep the I/O context alive through the close. An explicit pool stop
        // can discard that completion, so it must also release this reference.
        auto lifetime = std::make_shared<DisconnectLifetime>();
        lifetime->context = threading_;
        lifetime->on_stop.emplace(threading_->stopping_token(),
                                  [weak = std::weak_ptr(lifetime)] {
                                      if (auto closing = weak.lock()) {
                                          closing->context.reset();
                                      }
                                  });
        core_->async_disconnect(net::bind_executor(
            ThreadingContext::shutdown_executor(),
            [lifetime = std::move(lifetime)](boost::system::error_code) {
                (void)lifetime;
            }));
    } catch (...) {
        logging::log_error("Could not schedule threaded BiDi shutdown", {},
                           std::current_exception());
    }
}

auto ThreadedBiDiSession::async_connect(const std::string &ws_url)
    -> std::future<bool> {
    auto promise = std::make_shared<std::promise<bool>>();
    auto future = promise->get_future();
    if (threading_->get_io_executor().context().stopped()) {
        promise->set_value(false);
        return future;
    }
    core_->async_start(ws_url, [promise](boost::system::error_code ec) {
        promise->set_value(!ec);
    });
    return future;
}

auto ThreadedBiDiSession::send_command_await(const std::string &method,
                                             const boost::json::object &params,
                                             std::chrono::milliseconds timeout)
    -> boost::json::object {
    if (threading_->get_io_executor().running_in_this_thread()) {
        throw std::logic_error(
            "Blocking BiDi commands require a caller outside the I/O executor");
    }

    auto promise = std::make_shared<std::promise<ParsedResponse>>();
    auto future = promise->get_future();
    core_->send_command(
        method, params,
        [promise](ParsedResponse response) {
            promise->set_value(std::move(response));
        },
        timeout);
    if (future.wait_for(timeout + std::chrono::seconds(1)) !=
        std::future_status::ready) {
        throw std::runtime_error(
            "BiDi command executor did not complete the request");
    }
    return unwrap(future.get());
}

auto ThreadedBiDiSession::send_command_awaitable(std::string method,
                                                 boost::json::object params)
    -> net::awaitable<boost::json::object> {
    return await_response(
        shared_from_this(), std::move(method),
        boost::json::object(std::move(params), boost::json::storage_ptr{}));
}

auto ThreadedBiDiSession::await_response(
    std::shared_ptr<ThreadedBiDiSession> self, std::string method,
    boost::json::object params) -> net::awaitable<boost::json::object> {
    co_return unwrap(co_await self->core_->send_command_awaitable(
        method, std::move(params), std::chrono::seconds(30)));
}

auto ThreadedBiDiSession::on_cpu(
    EventHandler handler, std::shared_ptr<std::atomic<bool>> enabled) const
    -> BiDiSession::EventHandler {
    // I/O cleanup can still hold this listener after the adapter has gone.
    return [executor = std::weak_ptr(callback_executor_),
            handler = std::make_shared<EventHandler>(std::move(handler)),
            active = active_, enabled = std::move(enabled)](ParsedEvent event) {
        auto cpu = executor.lock();
        if (!cpu) {
            return;
        }
        net::post(*cpu, [handler, active, enabled, event = std::move(event)] {
            if (active->load(std::memory_order_acquire) &&
                (!enabled || enabled->load(std::memory_order_acquire))) {
                try {
                    (*handler)(event.method, event.params);
                } catch (...) {
                    logging::log_error("Threaded BiDi event handler failed", {},
                                       std::current_exception());
                }
            }
        });
    };
}

void ThreadedBiDiSession::subscribe_event(const std::string &method,
                                          EventHandler handler) {
    core_->observe_event(method, on_cpu(std::move(handler)));
}

void ThreadedBiDiSession::disconnect() {
    active_->store(false, std::memory_order_release);
    core_->disconnect();
}

auto ThreadedBiDiSession::subscribe(const std::string &method,
                                    const std::optional<std::string> &context,
                                    EventHandler handler) -> Subscription {
    Subscription subscription;
    subscription.session = weak_from_this();
    subscription.method = method;
    subscription.context = context;
    subscription.active = true;
    auto enabled = std::make_shared<std::atomic<bool>>(true);
    auto callback = on_cpu(std::move(handler), enabled);

    auto confirmed =
        context ? core_->subscribe_event_scoped_async(method, {*context},
                                                      std::move(callback))
                : core_->subscribe_event(method, std::move(callback));
    auto registration = std::make_shared<Subscription::Registration>(
        std::move(enabled), confirmed.weak());
    subscription.registration_ = registration;
    confirmed.finally(
        [registration](
            std::optional<std::shared_ptr<BiDiSession::Subscription>> handle,
            std::optional<asyncx::EC>, std::exception_ptr error) {
            if (handle &&
                registration->enabled->load(std::memory_order_acquire)) {
                registration->handle = std::move(*handle);
            } else if (error) {
                logging::log_error("Threaded BiDi subscription failed", {},
                                   error);
            }
        });
    return subscription;
}

auto ThreadedBiDiSession::subscribe_many(
    const std::vector<std::string> &methods,
    std::optional<std::vector<std::string>> contexts,
    const EventHandler &handler) -> std::vector<Subscription> {
    std::vector<Subscription> subscriptions;
    if (!contexts || contexts->empty()) {
        subscriptions.reserve(methods.size());
        for (const auto &method : methods) {
            subscriptions.push_back(subscribe(method, std::nullopt, handler));
        }
    } else {
        subscriptions.reserve(methods.size() * contexts->size());
        for (const auto &context : *contexts) {
            for (const auto &method : methods) {
                subscriptions.push_back(subscribe(method, context, handler));
            }
        }
    }
    return subscriptions;
}

ThreadedBiDiSession::Subscription::Subscription(Subscription &&other) noexcept
    : session(std::move(other.session)), method(std::move(other.method)),
      context(std::move(other.context)),
      active(std::exchange(other.active, false)),
      registration_(std::move(other.registration_)) {}

auto ThreadedBiDiSession::Subscription::operator=(Subscription &&other) noexcept
    -> Subscription & {
    if (this != &other) {
        cancel();
        session = std::move(other.session);
        method = std::move(other.method);
        context = std::move(other.context);
        active = std::exchange(other.active, false);
        registration_ = std::move(other.registration_);
    }
    return *this;
}

void ThreadedBiDiSession::Subscription::cancel() noexcept {
    if (registration_) {
        registration_->enabled->store(false, std::memory_order_release);
        registration_->confirmation.try_request_stop();
        registration_.reset();
    }
    active = false;
}

void ThreadedBiDiSession::Subscription::release() noexcept {
    if (registration_) {
        registration_->detached.store(true, std::memory_order_relaxed);
        registration_.reset();
    }
    active = false;
}

ThreadedBiDiSession::Subscription::~Subscription() noexcept { cancel(); }

} // namespace bidi::core
}
