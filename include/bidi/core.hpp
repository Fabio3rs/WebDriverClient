#pragma once
/**
 * @file core.hpp
 * @brief WebDriver BiDi envelopes and strand-serialized session state.
 *
 * Command IDs follow the js-uint range from the WebDriver BiDi Working Draft
 * of 2026-12-10. Incoming messages are parsed once before dispatch.
 *
 * Threading model expectations:
 * - Classes in this header assume they are used from a strand-serialized
 *   context (see `threading.hpp` for helpers). Public methods that can be
 *   called from other threads will document required synchronization.
 * - All WebSocket state transitions occur on the strand to eliminate mutexes.
 */

#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <source_location>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "asyncx.hpp"
#include "bidi/types/core.hpp"

namespace bidi {
class AutomationSession;
class Client;
class NetworkInterceptHandler;
} // namespace bidi

namespace bidi::core {

// Spec: BiDi message ID type (safe integer range 2^53-1)
using id_type = std::uint64_t;
static constexpr std::uint64_t MAX_SAFE_ID = 9007199254740991ULL; // 2^53-1

// Spec: Message envelope types
enum class MessageKind {
    Command,  // {id, method, params}
    Response, // {id, result} or {id, error, message}
    Event,    // {type: "event", method, params}
    Unknown
};

// Classify an envelope by its top-level markers.
[[nodiscard]] auto detect_message_kind(std::string_view payload) noexcept
    -> MessageKind;

// Spec: Check if ID is within safe integer range
[[nodiscard]] constexpr auto is_id_safe(std::uint64_t id) noexcept -> bool {
    return id <= MAX_SAFE_ID;
}

// Spec: Build command message {id, method, params}
[[nodiscard]] auto build_command(id_type id_value, std::string_view method,
                                 const boost::json::object &params = {})
    -> std::string;

// Spec: Parsed response structure
struct ParsedResponse {
    id_type id{};
    bool is_success{};
    boost::json::object result;
    std::optional<bidi::ErrorCode>
        error_code;             // Strong-typed W3C BiDi error code
    std::string error_code_raw; // Raw error string for unknown/future codes
    std::string error_message;
    std::string stacktrace; // W3C BiDi: optional, execution stack on errors
    // Additional fields for traceability/telemetry
    std::string method;   // original command method
    std::string trace_id; // locally generated trace id for correlation
    std::string raw_json; // raw received payload
    std::source_location trace_location; // where send_command was called
    std::chrono::steady_clock::duration
        latency{};               // duration between send and response
    bool timeout_expired{false}; // true if locally constructed due to timeout
    bool has_id{true}; // False for protocol errors with a null wire ID
};

[[nodiscard]] auto parse_response(std::string_view payload)
    -> std::optional<ParsedResponse>;

// Spec: Parsed event structure
struct ParsedEvent {
    std::string method;
    boost::json::object params;
};

[[nodiscard]] auto parse_event(std::string_view payload)
    -> std::optional<ParsedEvent>;

// ======================== WebSocket Transport ========================

namespace net = boost::asio;
namespace beast = boost::beast;
namespace ws = beast::websocket;

/**
 * @brief WebSocket client with strand-serialized state for BiDi protocol
 *
 * @section Thread Safety
 * ALL public methods except get_executor() must be called from strand context.
 * The strand is available via get_executor().
 *
 * Member access rules:
 * - write_queue_, is_writing_, handlers: STRAND-ONLY
 * - Connection state (host_, port_, target_): Set once during connect
 * - pending_responses_, event_handlers_, active_subscriptions_: STRAND-ONLY
 */
class WebSocketClient : public std::enable_shared_from_this<WebSocketClient> {
  public:
    using MessageHandler = std::function<void(std::string)>;
    using ErrorHandler = std::function<void(boost::system::error_code)>;
    using ConnectHandler = std::function<void(boost::system::error_code)>;

    explicit WebSocketClient(net::io_context &ioc);
    WebSocketClient(net::io_context &ioc,
                    std::chrono::steady_clock::duration connect_timeout);

    ~WebSocketClient() noexcept;
    WebSocketClient(const WebSocketClient &) = delete;
    WebSocketClient &operator=(const WebSocketClient &) = delete;

    // Each transport instance accepts a single connection. The associated
    // cancellation slot supports terminal cancellation during the handshake.
    template <class CompletionToken>
    auto async_connect(std::string_view url, CompletionToken &&token);

    template <class CompletionToken>
    auto async_send(std::string message, CompletionToken &&token);

    void set_message_handler(MessageHandler handler);
    void set_error_handler(ErrorHandler handler);
    void start_read_loop();

    void close() noexcept;

    template <typename CompletionToken>
    auto async_close(CompletionToken &&token);

    auto get_executor() const -> net::any_io_executor;

  private:
    friend class BiDiSession;
    class Transport;
    using Completion = std::move_only_function<void(boost::system::error_code)>;

    static void connect(std::shared_ptr<Transport> transport, std::string url,
                        Completion completion, std::stop_token stop);
    static void send(std::shared_ptr<Transport> transport, std::string message,
                     Completion completion);
    static void request_close(std::shared_ptr<Transport> transport,
                              Completion completion);
    template <typename Handler>
    static auto bind_completion(const net::any_io_executor &fallback,
                                Handler &&handler,
                                net::cancellation_slot slot = {}) -> Completion;
    template <typename Handler>
    static auto bind_connect_completion(const net::any_io_executor &fallback,
                                        Handler &&handler)
        -> std::pair<Completion, std::stop_token>;

    const std::shared_ptr<Transport> transport_;
};

// ======================== BiDi Session ========================

// BiDi session manager: handles pending requests and events
class BiDiSession : public std::enable_shared_from_this<BiDiSession> {
  public:
    using ResponseHandler = std::function<void(ParsedResponse)>;
    using EventHandler = std::function<void(ParsedEvent)>;

    // RAII subscription handle (auto-unsubscribes on destruction)
    class Subscription {
      public:
        Subscription() = default;
        ~Subscription() noexcept;
        Subscription(const Subscription &) = delete;
        auto operator=(const Subscription &) -> Subscription & = delete;
        Subscription(Subscription &&other) noexcept;
        auto operator=(Subscription &&other) noexcept -> Subscription &;

        void cancel() noexcept;
        // Detach: prevents refcount decrement on destruction
        void release() noexcept { active_ = false; }
        [[nodiscard]] auto is_active() const noexcept -> bool {
            return active_;
        }
        [[nodiscard]] auto subscription_id() const noexcept
            -> const std::string & {
            return subscription_id_;
        }

        [[nodiscard]] auto get_source_location() const noexcept
            -> const std::source_location & {
            return loc_;
        }

        void set_source_location(const std::source_location &loc) noexcept {
            loc_ = loc;
        }

      private:
        friend class BiDiSession;
        std::weak_ptr<BiDiSession> session_;
        std::string method_;
        // nullopt => global; otherwise specific contexts
        std::optional<std::vector<std::string>> contexts_;
        // identify specific handler to remove
        std::shared_ptr<EventHandler> handler_ptr_;
        std::string subscription_id_;
        std::source_location loc_{std::source_location::current()};
        bool active_{false};
    };

    explicit BiDiSession(std::shared_ptr<WebSocketClient> websocket);
    // Default constructible when transport will be injected later
    BiDiSession();

    // Send command and register response handler
    void send_command(
        std::string_view method, const boost::json::object &params,
        ResponseHandler handler,
        std::chrono::milliseconds timeout =
            std::chrono::milliseconds{kDefaultTimeout},
        const std::source_location &loc = std::source_location::current(),
        std::stop_token stop = {});

    // Awaitable version for coroutines
    [[nodiscard]] auto send_command_awaitable(
        std::string_view method, boost::json::object params,
        std::chrono::milliseconds timeout =
            std::chrono::milliseconds{kDefaultTimeout},
        std::source_location loc = std::source_location::current())
        -> boost::asio::awaitable<ParsedResponse>;

    // default timeout used across BiDi core for request operations
    static constexpr std::chrono::milliseconds kDefaultTimeout{60000};

    // Transport sender injection for async non-blocking sends used by core
    using TransportSender = std::function<void(
        const std::string &method, const boost::json::object &params,
        std::chrono::milliseconds timeout,
        std::function<void(bool, const boost::json::object &,
                           const std::string &, const std::string &)>
            on_complete)>;

    void set_transport_sender(TransportSender sender);

    // Subscribe to events (global scope). Returns RAII handle.
    [[nodiscard]] auto
    subscribe_event(std::string_view event_method, EventHandler handler,
                    std::source_location loc = std::source_location::current())
        -> asyncx::Async<std::shared_ptr<Subscription>>;
    [[nodiscard]] auto subscribe_event_awaitable(
        std::string event_method, EventHandler handler,
        std::source_location loc = std::source_location::current())
        -> boost::asio::awaitable<Subscription>;
    [[nodiscard]] auto subscribe_event_async(
        std::string event_method, EventHandler handler,
        std::source_location loc = std::source_location::current())
        -> asyncx::Async<std::shared_ptr<Subscription>>;
    // Remove the most recently registered global listener for this method.
    void unsubscribe_event(
        const std::string &event_method,
        std::source_location loc = std::source_location::current());

    // Subscribe to events scoped by contexts (deduped by refcount per context)
    [[nodiscard]] auto subscribe_event_scoped(
        const std::string &event_method,
        const std::vector<std::string> &contexts, EventHandler handler,
        std::source_location loc = std::source_location::current())
        -> Subscription;
    // Complete after the browser confirms the subscription.
    [[nodiscard]] auto subscribe_event_scoped_async(
        std::string_view event_method, std::vector<std::string> contexts,
        EventHandler handler,
        std::source_location loc = std::source_location::current())
        -> asyncx::Async<std::shared_ptr<Subscription>>;
    void unsubscribe_event_scoped(
        const std::string &event_method,
        const std::vector<std::string> &contexts,
        std::source_location loc = std::source_location::current());

    // Get executor for async operations
    auto get_executor() const -> net::any_io_executor;

    // Remove handler from event list (MUST be called from strand context for
    // thread-safety) WARNING: This is a low-level method - only call from
    // within strand execution context
    void remove_handler_from_event_list_unsafe(
        const std::string &method,
        const std::shared_ptr<EventHandler> &handler_ptr);

    // Start session (connect WebSocket and begin message processing)
    template <class CompletionToken>
    auto async_start(std::string_view websocket_url, CompletionToken &&token);

    // Graceful disconnect/close of the underlying WebSocket (non-blocking)
    void disconnect();

    // Async disconnect with full cleanup of WebSocket buffers
    template <typename CompletionToken>
    auto async_disconnect(CompletionToken &&token);

    // Pending requests: id -> response handler
    struct PendingEntry {
        ResponseHandler handler;
        std::string method;
        std::string trace_id; // propagated for logging correlation
        net::steady_timer timer;
        std::unique_ptr<std::stop_callback<std::function<void()>>>
            stop_callback;
        std::source_location trace_location; // where send_command was called

        std::chrono::steady_clock::time_point start;
        std::vector<std::string> unsubscribe_ids;
        bool shutdown_command = false;
    };

  private:
    friend class ThreadedBiDiSession;
    static void start(std::shared_ptr<BiDiSession> self, std::string url,
                      WebSocketClient::Completion completion,
                      std::stop_token stop);
    void start_with_stop(std::string url,
                         WebSocketClient::ConnectHandler handler,
                         std::stop_token stop);
    void observe_event(std::string method, EventHandler handler);
    void on_message(const std::string &payload);
    void on_error(const boost::system::error_code &error_code);

    static auto await_subscribe(std::shared_ptr<BiDiSession> self,
                                std::string event_method, EventHandler handler,
                                std::source_location loc)
        -> net::awaitable<Subscription>;
    void activate_subscription(const std::shared_ptr<Subscription> &sub,
                               const std::string &id);
    void
    unregister_event_listener(const std::string &method,
                              const std::shared_ptr<EventHandler> &callback,
                              std::source_location loc);
    void complete_subscribe(const std::string &method, ParsedResponse response);
    using Scope = std::pair<std::string, std::vector<std::string>>;
    using ScopedConfirmation =
        std::function<bool(std::string_view, std::string_view)>;
    struct ScopedListener {
        std::shared_ptr<EventHandler> handler;
        ScopedConfirmation confirm;
    };
    struct ScopedSubscription {
        std::string id;
        std::vector<ScopedListener> listeners;
    };

    auto make_scoped_subscription(std::string method,
                                  std::vector<std::string> contexts,
                                  EventHandler handler,
                                  std::source_location loc) -> Subscription;
    void register_scoped(const Scope &scope, ScopedListener listener,
                         std::source_location loc);
    void start_scoped_subscription(const Scope &scope,
                                   std::source_location loc);
    void complete_scoped(const Scope &scope, ParsedResponse response,
                         std::source_location loc);
    void unregister_scoped(const Scope &scope,
                           const std::shared_ptr<EventHandler> &callback,
                           std::source_location loc);
    friend class bidi::AutomationSession;
    friend class bidi::Client;
    friend class bidi::NetworkInterceptHandler;
    auto subscribe_group(boost::json::object params, std::source_location loc)
        -> asyncx::Async<Subscription>;
    void send_unsubscribe(std::string id, std::source_location loc);
    auto listeners_for(const ParsedEvent &event)
        -> std::vector<std::shared_ptr<EventHandler>>;
    using TopologyCompletion = std::function<void(bool, std::string_view)>;
    void ensure_context_topology(TopologyCompletion completion,
                                 std::source_location loc);
    auto await_context_topology(std::source_location loc)
        -> net::awaitable<void>;
    void complete_context_topology(std::string id,
                                   const ParsedResponse &response);
    void finish_context_topology(bool success, std::string_view error);
    void update_context_topology(const ParsedEvent &event);
    void remove_context_subtree(std::string_view context);
    [[nodiscard]] auto top_level_context(std::string_view context) const
        -> std::string_view;
    [[nodiscard]] auto
    context_matches(std::string_view context,
                    const std::vector<std::string> &scope) const -> bool;

    void start_command(
        std::string method, boost::json::object params, ResponseHandler handler,
        std::chrono::milliseconds timeout, std::source_location loc,
        std::stop_token stop, bool shutdown_command = false,
        std::optional<std::chrono::steady_clock::time_point> deadline = {});
    void queue_command(
        std::string method, boost::json::object params, ResponseHandler handler,
        std::chrono::milliseconds timeout, std::source_location loc,
        std::stop_token stop, bool shutdown_command,
        std::optional<std::chrono::steady_clock::time_point> deadline = {});
    auto send_cleanup_command(
        std::string_view method, boost::json::object params,
        std::chrono::milliseconds timeout,
        std::source_location loc = std::source_location::current())
        -> net::awaitable<ParsedResponse>;
    static auto await_command(std::shared_ptr<BiDiSession> self,
                              std::string method, boost::json::object params,
                              std::chrono::milliseconds timeout,
                              std::source_location loc, bool shutdown_command)
        -> net::awaitable<ParsedResponse>;
    void complete_request(
        ParsedResponse response,
        std::optional<std::chrono::steady_clock::time_point> received_at = {});
    void fail_pending(std::string_view code, std::string_view message);
    void begin_shutdown(std::string_view cancellation_code);
    static auto quiesce(std::shared_ptr<BiDiSession> self)
        -> net::awaitable<void>;
    void cancel_retries();
    [[nodiscard]] auto has_pending_operations() const -> bool;
    void complete_composed_operation();
    void notify_drained();
    static auto shutdown(std::shared_ptr<BiDiSession> self)
        -> net::awaitable<boost::system::error_code>;
    auto take_subscriptions() -> boost::json::array;
    static auto await_drain(std::shared_ptr<BiDiSession> self,
                            std::chrono::milliseconds timeout)
        -> net::awaitable<void>;

    // A closed AutomationSession can leave a retained client or session.
    // Destroy the transport and executor before releasing the owned context.
    std::shared_ptr<net::io_context> retained_io_context_;
    const std::shared_ptr<WebSocketClient> ws_;
    const net::any_io_executor executor_;
    id_type next_id_ = 1;
    bool disconnecting_ = false;
    bool shutdown_requested_ = false;
    bool shutdown_running_ = false;
    std::optional<boost::system::error_code> shutdown_result_;
    std::vector<std::shared_ptr<net::steady_timer>> shutdown_waiters_;

    std::unordered_map<id_type, PendingEntry> pending_responses_;
    std::atomic<std::size_t> pending_count_{0};
    std::size_t pending_subscription_commands_ = 0;
    std::optional<net::steady_timer> subscription_drain_;
    std::size_t active_composed_operations_ = 0;
    std::stop_source retry_stop_;
    std::vector<std::shared_ptr<net::steady_timer>> drain_waiters_;

    struct EventListener {
        std::shared_ptr<EventHandler> handler;
        bool subscribed = false;
    };
    std::unordered_map<std::string, std::vector<EventListener>> event_handlers_;
    std::map<Scope, ScopedSubscription> scoped_subscriptions_;
    using SubscribeCompletion =
        std::function<void(const ParsedResponse &, const std::string &)>;
    std::unordered_map<std::string, std::vector<SubscribeCompletion>>
        subscribe_callbacks_;

    // Active subscription IDs per event method (for unsubscribe operations)
    std::unordered_map<std::string, std::string> active_subscriptions_;
    std::unordered_set<std::string> remote_subscriptions_;

    using ContextParents = std::map<std::string, std::string, std::less<>>;
    ContextParents context_parents_;
    std::optional<std::map<std::string, std::optional<std::string>>>
        context_changes_;
    std::vector<TopologyCompletion> topology_waiters_;
    bool context_topology_ready_ = false;

    // Optional transport sender used by core to send async commands via
    // the underlying transport implementation (e.g., ThreadedBiDiSession).
    TransportSender transport_sender_;

  public:
    /**
     * @brief TEST ONLY: Inject message bypassing WebSocket
     *
     * @warning Must be called from strand context for thread safety.
     *          Only for unit tests - do not use in production code.
     *
     * @param payload JSON message to inject
     */
    void test_inject_message(std::string payload) {
        on_message(std::move(payload));
    }

    /**
     * @brief TEST ONLY: Inject error bypassing WebSocket
     * @warning Must be called from strand context.
     * @param error_code Error to inject
     */
    void test_inject_error(const boost::system::error_code &error_code) {
        on_error(error_code);
    }

    /**
     * @brief TEST ONLY: Get pending responses count
     * @return Number of pending requests
     */
    [[nodiscard]] auto test_pending_size() const -> std::size_t {
        return pending_count_.load(std::memory_order_relaxed);
    }

    /**
     * @brief TEST ONLY: Reserve capacity in pending_responses_ map
     *
     * @warning Must be called from strand context for thread safety.
     *          Only for stress tests to reduce allocations under high load.
     *
     * @param capacity Number of entries to reserve capacity for
     *
     * @rationale In stress tests with 1000+ concurrent requests, pre-allocating
     *            map capacity avoids multiple rehashing operations and improves
     *            performance. Not needed in production where load is typically
     *            lower and gradual growth is acceptable.
     */
    void test_reserve_pending(std::size_t capacity) {
        pending_responses_.reserve(capacity);
    }

    /**
     * @brief TEST ONLY: Clear all pending responses
     *
     * @warning Must be called from strand context for thread safety.
     *          Forcefully discards all in-flight requests without waiting
     *          for responses. Use only during cleanup/shutdown.
     */
    void test_pending_clear() {
        fail_pending("cancelled", "pending requests cleared");
    }

    /**
     * @brief TEST ONLY: Clear all event handlers
     *
     * @warning Must be called from strand context for thread safety.
     *          Removes all locally registered event handlers without
     *          unsubscribing from the server.
     */
    void test_clear_event_handlers() noexcept {
        try {
            event_handlers_.clear();
            scoped_subscriptions_.clear();
        } catch (...) {
            // Silently ignore - we're cleaning up anyway
        }
    }

    // Asynchronous variant that can be co_awaited on the session's executor.
    // This should be used when calling from within the io_context/strand so
    // the executor is not blocked.
    auto await_pending_operations_complete(std::chrono::milliseconds timeout)
        -> boost::asio::awaitable<void>;
};

// ======================== Template Implementations ========================

template <typename Handler>
auto WebSocketClient::bind_completion(const net::any_io_executor &fallback,
                                      Handler &&handler,
                                      net::cancellation_slot slot)
    -> Completion {
    auto work =
        net::make_work_guard(net::get_associated_executor(handler, fallback));
    return [work = std::move(work), handler = std::forward<Handler>(handler),
            slot](boost::system::error_code ec) mutable {
        auto allocator = net::get_associated_allocator(handler);
        auto executor = work.get_executor();
        net::post(executor,
                  net::bind_allocator(allocator, [handler = std::move(handler),
                                                  slot, ec]() mutable {
                      if (slot.is_connected()) {
                          slot.clear();
                      }
                      std::move(handler)(ec);
                  }));
        work.reset();
    };
}

template <typename Handler>
auto WebSocketClient::bind_connect_completion(
    const net::any_io_executor &fallback, Handler &&handler)
    -> std::pair<Completion, std::stop_token> {
    auto slot = net::get_associated_cancellation_slot(handler);
    std::stop_source stop(std::nostopstate);
    if (slot.is_connected()) {
        stop = std::stop_source{};
        slot.assign([stop](net::cancellation_type type) mutable {
            if ((type & net::cancellation_type::terminal) !=
                net::cancellation_type::none) {
                stop.request_stop();
            }
        });
    }
    return {bind_completion(fallback, std::forward<Handler>(handler), slot),
            stop.get_token()};
}

template <class CompletionToken>
auto WebSocketClient::async_connect(std::string_view url,
                                    CompletionToken &&token) {
    auto initiation = [transport = transport_, executor = get_executor(),
                       url = std::string(url)](auto &&handler) mutable {
        auto [completion, stop] = bind_connect_completion(
            executor, std::forward<decltype(handler)>(handler));
        connect(std::move(transport), std::move(url), std::move(completion),
                stop);
    };
    return net::async_initiate<CompletionToken,
                               void(boost::system::error_code)>(
        std::move(initiation), token);
}

template <class CompletionToken>
auto WebSocketClient::async_send(std::string message, CompletionToken &&token) {
    auto initiation = [transport = transport_, executor = get_executor(),
                       message = std::move(message)](auto &&handler) mutable {
        send(std::move(transport), std::move(message),
             bind_completion(executor,
                             std::forward<decltype(handler)>(handler)));
    };
    return net::async_initiate<CompletionToken,
                               void(boost::system::error_code)>(
        std::move(initiation), token);
}

template <class CompletionToken>
auto WebSocketClient::async_close(CompletionToken &&token) {
    auto initiation = [transport = transport_,
                       executor = get_executor()](auto &&handler) mutable {
        request_close(std::move(transport),
                      bind_completion(
                          executor, std::forward<decltype(handler)>(handler)));
    };
    return net::async_initiate<CompletionToken,
                               void(boost::system::error_code)>(
        std::move(initiation), token);
}

template <class CompletionToken>
auto BiDiSession::async_start(std::string_view websocket_url,
                              CompletionToken &&token) {
    auto initiation = [self = shared_from_this(),
                       url =
                           std::string(websocket_url)](auto &&handler) mutable {
        auto [completion, stop] = WebSocketClient::bind_connect_completion(
            self->get_executor(), std::forward<decltype(handler)>(handler));
        start(std::move(self), std::move(url), std::move(completion), stop);
    };
    return net::async_initiate<CompletionToken,
                               void(boost::system::error_code)>(
        std::move(initiation), token);
}

template <typename CompletionToken>
auto BiDiSession::async_disconnect(CompletionToken &&token) {
    auto initiation = [self = shared_from_this()](auto &&handler) {
        auto completion = WebSocketClient::bind_completion(
            self->executor_, std::forward<decltype(handler)>(handler));
        net::post(self->executor_, [self, completion =
                                              std::move(completion)]() mutable {
            self->begin_shutdown("shutdown");
            net::co_spawn(
                self->executor_, shutdown(self),
                [completion = std::move(completion)](
                    std::exception_ptr failure,
                    boost::system::error_code error) mutable {
                    completion(
                        failure ? make_error_code(boost::system::errc::io_error)
                                : error);
                });
        });
    };
    return net::async_initiate<CompletionToken,
                               void(boost::system::error_code)>(
        std::move(initiation), token);
}

} // namespace bidi::core
