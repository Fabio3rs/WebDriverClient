#pragma once

#include "bidi/core.hpp"
#include "bidi/threading.hpp"

#include <atomic>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace bidi::core {

// Adapts BiDiSession to a caller-provided I/O and CPU thread pool.
class ThreadedBiDiSession
    : public std::enable_shared_from_this<ThreadedBiDiSession> {
  public:
    explicit ThreadedBiDiSession(std::shared_ptr<ThreadingContext> threading);
    ~ThreadedBiDiSession() noexcept;

    ThreadedBiDiSession(const ThreadedBiDiSession &) = delete;
    auto operator=(const ThreadedBiDiSession &)
        -> ThreadedBiDiSession & = delete;

    [[nodiscard]] auto async_connect(const std::string &ws_url)
        -> std::future<bool>;

    // The blocking adapter is for callers outside the I/O executor.
    [[nodiscard]] auto send_command_await(
        const std::string &method, const boost::json::object &params = {},
        std::chrono::milliseconds timeout = std::chrono::milliseconds{30000})
        -> boost::json::object;

    [[nodiscard]] auto send_command_awaitable(std::string method,
                                              boost::json::object params = {})
        -> net::awaitable<boost::json::object>;

    using EventHandler =
        std::function<void(const std::string &, const boost::json::object &)>;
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
                   const EventHandler &handler) -> std::vector<Subscription>;

  private:
    static auto await_response(std::shared_ptr<ThreadedBiDiSession> self,
                               std::string method, boost::json::object params)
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
