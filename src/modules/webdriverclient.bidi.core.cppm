module;

#include <cassert>

/**
 * @file webdriverclient.bidi.core.cppm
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

export module webdriverclient.bidi.core;

export import webdriverclient.asyncx;
export import webdriverclient.bidi.message_types;
import webdriverclient.bidi.ids;
import webdriverclient.logging;

// These friend declarations and their definitions share global-module
// attachment across the transport, client and session interfaces.
extern "C++" {
namespace bidi {
class AutomationSession;
class Client;
class NetworkInterceptHandler;
namespace core {
class ThreadedBiDiSession;
}
} // namespace bidi
}

export namespace bidi::core {

inline constexpr std::uint64_t MAX_SAFE_ID = 9007199254740991ULL; // 2^53-1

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

[[nodiscard]] auto parse_response(std::string_view payload)
    -> std::optional<ParsedResponse>;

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

namespace bidi::core {

/// Configuration constants
namespace {
/// @brief Maximum allowed WebSocket message payload (DoS protection)
/// @note Set to 10 MB to prevent memory exhaustion attacks
constexpr std::size_t MAX_PAYLOAD_SIZE = 10ULL * 1024ULL * 1024ULL;
} // anonymous namespace

// W3C WebDriver BiDi Working Draft (2026-12-10), section 3.1.
// https://www.w3.org/TR/2026/WD-webdriver-bidi-20261210/#definition
namespace {

auto string_field(const boost::json::object &object, std::string_view key)
    -> const boost::json::string * {
    const auto *entry = object.if_contains(key);
    return entry ? entry->if_string() : nullptr;
}

auto is_subscription_command(std::string_view method) -> bool {
    return method == ids::methods::session_subscribe ||
           method == ids::methods::session_unsubscribe;
}

template <class Task> auto cancel_subscription_wait(const Task &result) {
    // Keep the wire request pending so its eventual ID can be rolled back.
    return std::make_shared<asyncx::detail::StopCallback>(
        result.get_stop_token(),
        [executor = result.get_executor(), weak = result.weak()] {
            net::post(executor,
                      [weak] { weak.try_fail(net::error::operation_aborted); });
        });
}

auto wire_id(const boost::json::value *value) -> std::optional<id_type> {
    if (value) {
        boost::system::error_code ec;
        const auto id = value->to_number<id_type>(ec);
        if (!ec && (value->is_int64() || value->is_uint64()) &&
            is_id_safe(id)) {
            return id;
        }
    }
    return std::nullopt;
}

auto failed_response(id_type id, std::string_view code,
                     std::string_view message) -> ParsedResponse {
    ParsedResponse response;
    response.id = id;
    response.error_code = bidi::ErrorCode::UnknownError;
    response.error_code_raw = code;
    response.error_message = message;
    response.timeout_expired = code == "timeout";
    return response;
}

auto timeout_response(id_type id) -> ParsedResponse {
    return failed_response(id, "timeout", "operation timed out");
}

auto classify(const boost::json::object &object) -> MessageKind {
    if (const auto *type = string_field(object, "type")) {
        if (*type == "event") {
            return MessageKind::Event;
        }
        if (*type == "success" || *type == "error") {
            return MessageKind::Response;
        }
    } else if (!object.contains("type") && object.contains("id") &&
               string_field(object, "method")) {
        return MessageKind::Command;
    }
    return MessageKind::Unknown;
}

auto response_from_object(boost::json::object &object)
    -> std::optional<ParsedResponse> {
    const auto *type = string_field(object, "type");
    if (!type || (*type != "success" && *type != "error")) {
        return std::nullopt;
    }
    const auto *id_value = object.if_contains("id");
    const auto id = wire_id(id_value);
    const bool uncorrelated =
        *type == "error" && id_value && id_value->is_null();
    if (!id && !uncorrelated) {
        return std::nullopt;
    }

    ParsedResponse response;
    response.id = id.value_or(0);
    response.has_id = id.has_value();
    if (*type == "success") {
        auto *result = object.if_contains("result");
        if (!result || !result->is_object()) {
            return failed_response(*id, "protocol_error",
                                   "invalid success result");
        }
        response.is_success = true;
        response.result = std::move(result->as_object());
        return response;
    }

    const auto *error = string_field(object, "error");
    const auto *message = string_field(object, "message");
    const auto *stack = string_field(object, "stacktrace");
    if (!error || !message || (object.contains("stacktrace") && !stack)) {
        response = failed_response(response.id, "protocol_error",
                                   "invalid error response");
        response.has_id = id.has_value();
        return response;
    }
    response.error_code_raw = *error;
    response.error_code = bidi::types::core::parse_error_code(*error);
    response.error_message = *message;
    if (stack) {
        response.stacktrace = *stack;
    }
    return response;
}

auto event_from_object(boost::json::object &object)
    -> std::optional<ParsedEvent> {
    const auto *type = string_field(object, "type");
    const auto *method = string_field(object, "method");
    auto *params = object.if_contains("params");
    if (!type || *type != "event" || !method || method->empty() || !params ||
        !params->is_object()) {
        return std::nullopt;
    }
    return ParsedEvent{std::string(*method), std::move(params->as_object())};
}

} // namespace

auto detect_message_kind(std::string_view payload) noexcept -> MessageKind {
    try {
        boost::system::error_code ec;
        auto value = boost::json::parse(payload, ec);
        return !ec && value.is_object() ? classify(value.as_object())
                                        : MessageKind::Unknown;
    } catch (...) {
        return MessageKind::Unknown;
    }
}

auto build_command(id_type id_value, std::string_view method,
                   const boost::json::object &params) -> std::string {
    if (!is_id_safe(id_value)) {
        throw std::out_of_range("BiDi command ID exceeds the js-uint range");
    }
    return boost::json::serialize(
        boost::json::object{{"id", static_cast<std::int64_t>(id_value)},
                            {"method", method},
                            {"params", params}});
}

auto parse_response(std::string_view payload) -> std::optional<ParsedResponse> {
    boost::system::error_code ec;
    auto value = boost::json::parse(payload, ec);
    return !ec && value.is_object() ? response_from_object(value.as_object())
                                    : std::nullopt;
}

auto parse_event(std::string_view payload) -> std::optional<ParsedEvent> {
    boost::system::error_code ec;
    auto value = boost::json::parse(payload, ec);
    return !ec && value.is_object() ? event_from_object(value.as_object())
                                    : std::nullopt;
}

// ============================================================================
// WebSocketClient Implementation - Thread-safe async WebSocket operations
// ============================================================================

class WebSocketClient::Transport
    : public std::enable_shared_from_this<Transport> {
  public:
    Transport(net::io_context &ioc,
              std::chrono::steady_clock::duration connect_timeout)
        : strand(net::make_strand(ioc)), resolver_(strand), stream_(strand),
          connect_timer_(strand), close_timer_(strand), lifetime_(strand),
          connect_timeout_(connect_timeout) {
        stream_.read_message_max(MAX_PAYLOAD_SIZE);
    }

    struct SessionBinding {
        std::weak_ptr<BiDiSession> owner;
        MessageHandler on_message;
        ErrorHandler on_error;
    };

    [[nodiscard]] auto owns_connection(const BiDiSession *session) const
        -> bool {
        return session_owner_.lock().get() == session;
    }

    void connect(std::string url, Completion completion, std::stop_token stop,
                 std::optional<SessionBinding> binding = {}) {
        if (stop.stop_requested()) {
            completion(net::error::operation_aborted);
            return;
        }
        if (state_ != State::idle) {
            completion(state_ == State::open || state_ == State::connecting
                           ? net::error::already_started
                           : net::error::operation_aborted);
            return;
        }

        // Retain support for the authority and target without a scheme.
        const auto separator = url.find("://");
        if (separator == std::string::npos ||
            separator > url.find_first_of("/?#")) {
            url.insert(0, "ws://");
        }

        const auto endpoint = boost::urls::parse_uri(url);
        using boost::system::errc::make_error_code;
        if (!endpoint || !endpoint->has_authority() ||
            endpoint->encoded_host().empty() || endpoint->has_fragment() ||
            endpoint->has_userinfo() ||
            (endpoint->has_port() && endpoint->port_number() == 0)) {
            completion(make_error_code(boost::system::errc::invalid_argument));
            return;
        }
        if (endpoint->scheme_id() != boost::urls::scheme::ws) {
            completion(
                make_error_code(boost::system::errc::protocol_not_supported));
            return;
        }

        const auto host = endpoint->host_address();
        if (std::ranges::any_of(host, [](char ch) {
                const auto byte = static_cast<unsigned char>(ch);
                return byte <= 0x20 || byte == 0x7f;
            })) {
            completion(make_error_code(boost::system::errc::invalid_argument));
            return;
        }
        if (connect_timeout_ <= std::chrono::steady_clock::duration::zero()) {
            completion(net::error::timed_out);
            return;
        }

        const auto port = endpoint->has_port()
                              ? std::to_string(endpoint->port_number())
                              : "80";
        const auto host_header = endpoint->encoded_host();
        authority_.assign(host_header.data(), host_header.size());
        if (port != "80") {
            authority_.append(":").append(port);
        }
        const auto path = endpoint->encoded_path();
        const auto query = endpoint->encoded_query();
        target_.assign(path.empty() ? "/" : path.data(),
                       path.empty() ? 1 : path.size());
        if (!query.empty()) {
            target_.append("?").append(query.data(), query.size());
        }

        if (binding) {
            session_owner_ = std::move(binding->owner);
            on_message = std::move(binding->on_message);
            on_error = std::move(binding->on_error);
        }
        state_ = State::connecting;
        auto pending = std::make_shared<Completion>(std::move(completion));
        connect_completion_ = pending;
        // The io_context owns this pin even when Beast parks a callback
        // inside the stream. Keep the completion here as well, since it may
        // own the session that owns this transport.
        lifetime_.expires_at(net::steady_timer::time_point::max());
        lifetime_.async_wait(
            [self = shared_from_this(),
             pending = std::move(pending)](boost::system::error_code) {
                (void)self;
                (void)pending;
            });
        connect_timer_.expires_after(connect_timeout_);
        connect_timer_.async_wait([weak = weak_from_this()](auto ec) {
            if (!ec) {
                if (auto self = weak.lock();
                    self && self->state_ == State::connecting) {
                    self->terminate(net::error::timed_out);
                }
            }
        });
        if (stop.stop_possible()) {
            connect_stop_.emplace(stop, [weak = weak_from_this()] {
                if (auto self = weak.lock()) {
                    net::post(self->strand, [weak] {
                        if (auto active = weak.lock();
                            active && active->state_ == State::connecting) {
                            active->close({});
                        }
                    });
                }
            });
        }
        resolver_.async_resolve(
            host, port,
            [self = shared_from_this()](auto ec, const auto &results) {
                if (ec || self->state_ != State::connecting ||
                    self->connect_deadline_elapsed()) {
                    self->finish_connect(ec);
                    return;
                }

                self->opening_socket_ = true;
                beast::get_lowest_layer(self->stream_)
                    .async_connect(results,
                                   [self](auto connect_ec, const auto &) {
                                       self->on_tcp_connect(connect_ec);
                                   });
            });
    }

    void send(std::string message, Completion completion,
              std::move_only_function<bool()> can_write = {}) {
        if (state_ != State::open) {
            completion(state_ == State::idle || state_ == State::connecting
                           ? net::error::not_connected
                           : net::error::operation_aborted);
            return;
        }
        writes_.emplace_back(std::move(message), std::move(completion),
                             std::move(can_write));
        write_next();
    }

    void read_next() {
        if (state_ != State::open || reading_) {
            return;
        }

        reading_ = true;
        stream_.async_read(read_buffer_, [weak = weak_from_this()](
                                             auto ec, std::size_t) {
            auto self = weak.lock();
            if (!self) {
                return;
            }
            self->reading_ = false;
            if (self->state_ == State::closed) {
                self->complete_close();
                return;
            }
            if (ec) {
                if (!self->handshaking_close_) {
                    const bool orderly = self->state_ == State::closing &&
                                         ec == ws::error::closed;
                    self->terminate(orderly ? boost::system::error_code{} : ec);
                }
                return;
            }
            if (self->state_ == State::open && self->on_message) {
                auto message =
                    beast::buffers_to_string(self->read_buffer_.data());
                self->read_buffer_.consume(self->read_buffer_.size());
                // Apply this message before starting another read. A
                // subscription confirmation can enqueue registration work
                // that must precede the next event notification.
                try {
                    self->on_message(std::move(message));
                } catch (...) {
                    self->read_next();
                    throw;
                }
                self->read_next();
                return;
            }

            self->read_buffer_.consume(self->read_buffer_.size());
            self->read_next();
        });
    }

    void close(Completion completion) {
        if (completion) {
            close_completions_.push_back(std::move(completion));
        }
        switch (state_) {
        case State::idle:
        case State::connecting:
            state_ = State::closing;
            terminate({});
            break;
        case State::open:
            state_ = State::closing;
            abort_queued_writes();
            close_timer_.expires_after(std::chrono::seconds(2));
            waiting_for_deadline_ = true;
            close_timer_.async_wait([self = shared_from_this()](auto ec) {
                self->waiting_for_deadline_ = false;
                if (!ec && self->state_ == State::closing) {
                    self->terminate(net::error::timed_out);
                } else {
                    self->complete_close();
                }
            });
            start_close_handshake();
            break;
        case State::closing:
            break;
        case State::closed:
            complete_close();
            break;
        }
    }

    void set_message_handler(MessageHandler handler) {
        if (state_ != State::closed) {
            on_message = std::move(handler);
        }
    }

    void set_error_handler(ErrorHandler handler) {
        if (state_ != State::closed) {
            on_error = std::move(handler);
        }
    }

    net::strand<net::io_context::executor_type> strand;

  private:
    enum class State { idle, connecting, open, closing, closed };

    [[nodiscard]] auto connect_deadline_elapsed() const -> bool {
        return connect_timer_.expiry() <= std::chrono::steady_clock::now();
    }

    void on_tcp_connect(boost::system::error_code ec) {
        if (ec || state_ != State::connecting || connect_deadline_elapsed()) {
            finish_connect(ec);
            return;
        }

        stream_.set_option(
            ws::stream_base::decorator([](ws::request_type &req) {
                req.set(beast::http::field::user_agent, "bidi-core/1.0");
            }));
        stream_.async_handshake(authority_, target_,
                                [weak = weak_from_this()](auto ec) {
                                    if (auto self = weak.lock()) {
                                        self->finish_connect(ec);
                                    }
                                });
    }

    void finish_connect(boost::system::error_code ec) {
        opening_socket_ = false;
        if (state_ != State::connecting) {
            complete_close();
            return;
        }
        if (connect_deadline_elapsed()) {
            ec = net::error::timed_out;
        }
        if (ec) {
            terminate(ec);
            return;
        }

        state_ = State::open;
        complete_connect({});
        read_next();
    }

    void complete_connect(boost::system::error_code ec) {
        boost::system::error_code ignored;
        connect_timer_.cancel(ignored);
        connect_stop_.reset();
        if (auto pending = std::exchange(connect_completion_, {}).lock()) {
            auto completion = std::exchange(*pending, {});
            completion(ec);
        }
    }

    void write_next() {
        if (state_ != State::open || writing_) {
            return;
        }

        while (!writes_.empty()) {
            auto write = std::move(writes_.front());
            writes_.pop_front();
            if (write.can_write && !write.can_write()) {
                write.completion(net::error::operation_aborted);
                continue;
            }
            start_write(std::move(write.message), std::move(write.completion));
            return;
        }
    }

    void start_write(std::string message, Completion completion) {
        auto payload = std::make_shared<const std::string>(std::move(message));
        writing_ = true;
        stream_.async_write(
            net::buffer(*payload),
            [weak = weak_from_this(), payload,
             completion = std::move(completion)](auto ec, std::size_t) mutable {
                auto self = weak.lock();
                if (!self) {
                    return;
                }
                self->writing_ = false;
                completion(ec);
                if (self->state_ == State::closed) {
                    self->complete_close();
                } else if (ec) {
                    self->terminate(ec);
                } else if (self->state_ == State::closing) {
                    self->start_close_handshake();
                } else {
                    self->write_next();
                }
            });
    }

    void start_close_handshake() {
        if (writing_ || handshaking_close_) {
            return;
        }
        handshaking_close_ = true;
        stream_.async_close(ws::close_code::normal, [weak = weak_from_this()](
                                                        auto ec) {
            auto self = weak.lock();
            if (!self) {
                return;
            }
            self->handshaking_close_ = false;
            if (self->state_ == State::closing) {
                self->terminate(
                    ec == ws::error::closed ? boost::system::error_code{} : ec);
            } else {
                self->complete_close();
            }
        });
    }

    void abort_queued_writes() {
        auto writes = std::exchange(writes_, {});
        for (auto &write : writes) {
            write.completion(net::error::operation_aborted);
        }
    }

    void terminate(boost::system::error_code ec) {
        auto error_handler = std::exchange(on_error, {});
        const bool requested = state_ == State::closing;
        state_ = State::closed;
        close_result_ = requested ? ec : boost::system::error_code{};
        resolver_.cancel();
        boost::system::error_code ignored;
        close_timer_.cancel(ignored);
        beast::get_lowest_layer(stream_).close();
        on_message = {};
        complete_connect(ec ? ec : net::error::operation_aborted);
        abort_queued_writes();
        complete_close();

        if (ec && !requested && error_handler) {
            net::post(strand, [handler = std::move(error_handler), ec] {
                handler(ec);
            });
        }
    }

    void complete_close() {
        if (state_ != State::closed || opening_socket_ || reading_ ||
            writing_ || handshaking_close_ || waiting_for_deadline_) {
            return;
        }

        stream_.set_option(ws::stream_base::timeout{
            ws::stream_base::none(), ws::stream_base::none(), false});
        boost::system::error_code ignored;
        lifetime_.cancel(ignored);
        read_buffer_ = beast::flat_buffer{};
        auto completions = std::exchange(close_completions_, {});
        for (auto &completion : completions) {
            completion(close_result_);
        }
    }

    net::ip::tcp::resolver resolver_;
    ws::stream<beast::tcp_stream> stream_;
    beast::flat_buffer read_buffer_;
    net::steady_timer connect_timer_;
    net::steady_timer close_timer_;
    net::steady_timer lifetime_;
    const std::chrono::steady_clock::duration connect_timeout_;
    State state_ = State::idle;
    std::string authority_;
    std::string target_;
    std::weak_ptr<Completion> connect_completion_;
    std::optional<std::stop_callback<std::function<void()>>> connect_stop_;
    struct QueuedWrite {
        std::string message;
        Completion completion;
        std::move_only_function<bool()> can_write;
    };
    std::deque<QueuedWrite> writes_;
    std::vector<Completion> close_completions_;
    boost::system::error_code close_result_;
    MessageHandler on_message;
    ErrorHandler on_error;
    std::weak_ptr<BiDiSession> session_owner_;
    bool opening_socket_ = false;
    bool reading_ = false;
    bool writing_ = false;
    bool handshaking_close_ = false;
    bool waiting_for_deadline_ = false;
};

WebSocketClient::WebSocketClient(net::io_context &ioc)
    : WebSocketClient(ioc, std::chrono::seconds(30)) {}

WebSocketClient::WebSocketClient(
    net::io_context &ioc, std::chrono::steady_clock::duration connect_timeout)
    : transport_(std::make_shared<Transport>(ioc, connect_timeout)) {}

WebSocketClient::~WebSocketClient() noexcept { close(); }

auto WebSocketClient::get_executor() const -> net::any_io_executor {
    return transport_->strand;
}

void WebSocketClient::connect(std::shared_ptr<Transport> transport,
                              std::string url, Completion completion,
                              std::stop_token stop) {
    auto executor = transport->strand;
    net::post(executor, [transport = std::move(transport), url = std::move(url),
                         completion = std::move(completion), stop]() mutable {
        transport->connect(std::move(url), std::move(completion), stop);
    });
}

void WebSocketClient::send(std::shared_ptr<Transport> transport,
                           std::string message, Completion completion) {
    auto executor = transport->strand;
    net::post(executor,
              [transport = std::move(transport), message = std::move(message),
               completion = std::move(completion)]() mutable {
                  transport->send(std::move(message), std::move(completion));
              });
}

void WebSocketClient::request_close(std::shared_ptr<Transport> transport,
                                    Completion completion) {
    auto executor = transport->strand;
    net::post(executor, [transport = std::move(transport),
                         completion = std::move(completion)]() mutable {
        transport->close(std::move(completion));
    });
}

void WebSocketClient::set_message_handler(MessageHandler handler) {
    net::post(transport_->strand,
              [transport = transport_, handler = std::move(handler)]() mutable {
                  transport->set_message_handler(std::move(handler));
              });
}

void WebSocketClient::set_error_handler(ErrorHandler handler) {
    net::post(transport_->strand,
              [transport = transport_, handler = std::move(handler)]() mutable {
                  transport->set_error_handler(std::move(handler));
              });
}

void WebSocketClient::start_read_loop() {
    net::post(transport_->strand,
              [transport = transport_] { transport->read_next(); });
}

void WebSocketClient::close() noexcept {
    try {
        request_close(transport_, {});
    } catch (...) {
        bidi::logging::log_error("Could not schedule WebSocket close", {},
                                 std::current_exception(), "");
    }
}

// ============================================================================
// BiDiSession Implementation - W3C WebDriver BiDi protocol session management
// ============================================================================

/// @brief Construct BiDiSession with WebSocket transport
/// @param websocket Shared pointer to configured WebSocketClient
/// @note Session manages command-response correlation and event subscriptions
BiDiSession::BiDiSession(std::shared_ptr<WebSocketClient> websocket)
    : ws_(std::move(websocket)),
      executor_(ws_ ? ws_->get_executor()
                    : net::any_io_executor(
                          net::make_strand(net::system_executor{}))) {}

BiDiSession::BiDiSession() : BiDiSession(nullptr) {}

void BiDiSession::start(std::shared_ptr<BiDiSession> self, std::string url,
                        WebSocketClient::Completion completion,
                        std::stop_token stop) {
    auto executor = self->executor_;
    net::post(executor, [self = std::move(self), url = std::move(url),
                         completion = std::move(completion), stop]() mutable {
        if (!self->ws_ || self->disconnecting_ || self->shutdown_requested_ ||
            stop.stop_requested()) {
            completion(net::error::operation_aborted);
            return;
        }
        auto weak = self->weak_from_this();
        self->ws_->transport_->connect(
            std::move(url), std::move(completion), stop,
            WebSocketClient::Transport::SessionBinding{
                .owner = weak,
                .on_message =
                    [weak](const std::string &message) {
                        if (auto session = weak.lock()) {
                            session->on_message(message);
                        }
                    },
                .on_error =
                    [weak](auto ec) {
                        if (auto session = weak.lock()) {
                            session->on_error(ec);
                        }
                    }});
    });
}

void BiDiSession::start_with_stop(std::string url,
                                  WebSocketClient::ConnectHandler handler,
                                  std::stop_token stop) {
    start(shared_from_this(), std::move(url),
          WebSocketClient::bind_completion(executor_, std::move(handler)),
          stop);
}

void BiDiSession::set_transport_sender(TransportSender sender) {
    net::post(executor_, [self = shared_from_this(),
                          sender = std::move(sender)]() mutable {
        self->transport_sender_ = std::move(sender);
    });
}

void BiDiSession::send_command(std::string_view method,
                               const boost::json::object &params,
                               ResponseHandler handler,
                               std::chrono::milliseconds timeout,
                               const std::source_location &loc,
                               std::stop_token stop) {
    queue_command(std::string(method),
                  boost::json::object(params, boost::json::storage_ptr{}),
                  std::move(handler), timeout, loc, stop, false);
}

void BiDiSession::queue_command(
    std::string method, boost::json::object params, ResponseHandler handler,
    std::chrono::milliseconds timeout, std::source_location loc,
    std::stop_token stop, bool shutdown_command,
    std::optional<std::chrono::steady_clock::time_point> deadline) {
    net::post(executor_,
              [self = shared_from_this(), method = std::move(method),
               params = std::move(params), handler = std::move(handler),
               timeout, loc, stop, shutdown_command, deadline]() mutable {
                  self->start_command(std::move(method), std::move(params),
                                      std::move(handler), timeout, loc, stop,
                                      shutdown_command, deadline);
              });
}

void BiDiSession::start_command(
    std::string method, boost::json::object params, ResponseHandler handler,
    std::chrono::milliseconds timeout, std::source_location loc,
    std::stop_token stop, bool shutdown_command,
    std::optional<std::chrono::steady_clock::time_point> deadline) {
    const auto expired =
        deadline && *deadline <= std::chrono::steady_clock::now();
    const bool has_transport =
        transport_sender_ || (ws_ && ws_->transport_->owns_connection(this));
    if (stop.stop_requested() ||
        ((disconnecting_ || shutdown_requested_) && !shutdown_command) ||
        !has_transport || expired) {
        auto response =
            failed_response(0, "transport", "WebSocket not connected");
        if (stop.stop_requested()) {
            response = failed_response(0, "cancelled", "operation cancelled");
        } else if (disconnecting_ || shutdown_requested_) {
            response = failed_response(0, "shutdown", "session disconnecting");
        } else if (expired) {
            response = timeout_response(0);
        }
        response.method = std::move(method);
        response.trace_location = loc;
        if (handler) {
            handler(std::move(response));
        }
        return;
    }

    if (!is_id_safe(next_id_)) {
        auto response =
            failed_response(0, "internal_error", "BiDi command IDs exhausted");
        response.method = std::move(method);
        response.trace_location = loc;
        if (handler) {
            handler(std::move(response));
        }
        return;
    }

    const auto id = next_id_++;
    auto message =
        transport_sender_ ? std::string{} : build_command(id, method, params);
    auto [it, inserted] = pending_responses_.try_emplace(
        id, PendingEntry{.handler = std::move(handler),
                         .method = std::move(method),
                         .trace_id = bidi::logging::make_trace_id(),
                         .timer = net::steady_timer(executor_),
                         .stop_callback = {},
                         .trace_location = loc,
                         .start = std::chrono::steady_clock::now(),
                         .unsubscribe_ids = {},
                         .shutdown_command = shutdown_command});
    assert(inserted);
    static_cast<void>(inserted);
    pending_count_.store(pending_responses_.size(), std::memory_order_relaxed);
    if (is_subscription_command(it->second.method)) {
        ++pending_subscription_commands_;
        if (it->second.method == ids::methods::session_unsubscribe) {
            const auto *field = params.if_contains("subscriptions");
            if (const auto *ids = field ? field->if_array() : nullptr) {
                for (const auto &value : *ids) {
                    if (const auto *id_value = value.if_string()) {
                        it->second.unsubscribe_ids.emplace_back(*id_value);
                    }
                }
            }
        }
    }

    auto weak = weak_from_this();
    if (stop.stop_possible()) {
        it->second.stop_callback =
            std::make_unique<std::stop_callback<std::function<void()>>>(
                stop, [weak, id] {
                    if (auto self = weak.lock()) {
                        auto executor = self->executor_;
                        net::post(executor, [weak, id] {
                            if (auto session = weak.lock()) {
                                session->complete_request(failed_response(
                                    id, "cancelled", "operation cancelled"));
                            }
                        });
                    }
                });
        if (stop.stop_requested()) {
            complete_request(
                failed_response(id, "cancelled", "operation cancelled"));
            return;
        }
    }
    if (deadline) {
        it->second.timer.expires_at(*deadline);
    } else {
        it->second.timer.expires_after(timeout);
    }
    it->second.timer.async_wait(
        [self = shared_from_this(), id](boost::system::error_code ec) {
            if (!ec) {
                self->complete_request(timeout_response(id));
            }
        });

    try {
        if (transport_sender_) {
            if (deadline) {
                const auto remaining =
                    *deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    complete_request(timeout_response(id));
                    return;
                }
                timeout =
                    std::chrono::ceil<std::chrono::milliseconds>(remaining);
            }
            const auto transport_method = it->second.method;
            transport_sender_(
                transport_method, params, timeout,
                [weak, id](bool success, const boost::json::object &result,
                           const std::string &code,
                           const std::string &message) {
                    if (auto self = weak.lock()) {
                        const auto received_at =
                            std::chrono::steady_clock::now();
                        auto response =
                            success ? ParsedResponse{}
                                    : failed_response(id, code, message);
                        response.id = id;
                        response.is_success = success;
                        // Materialize values before leaving the transport
                        // callback.
                        response.result = boost::json::object(
                            result, boost::json::storage_ptr{});
                        auto executor = self->executor_;
                        net::post(executor, [self = std::move(self),
                                             response = std::move(response),
                                             received_at]() mutable {
                            self->complete_request(std::move(response),
                                                   received_at);
                        });
                    }
                });
            return;
        }

        auto written = WebSocketClient::bind_completion(
            executor_, [weak, id](boost::system::error_code ec) {
                if (ec) {
                    if (auto self = weak.lock()) {
                        self->complete_request(
                            failed_response(id, "transport", ec.message()));
                    }
                }
            });
        // The session and transport share a strand. Recheck command admission
        // when the payload reaches the head of the write queue.
        ws_->transport_->send(
            std::move(message), std::move(written), [weak, id, stop] {
                auto self = weak.lock();
                if (!self) {
                    return false;
                }
                const auto pending = self->pending_responses_.find(id);
                if (pending == self->pending_responses_.end()) {
                    return false;
                }
                if (stop.stop_requested()) {
                    self->complete_request(failed_response(
                        id, "cancelled", "operation cancelled"));
                    return false;
                }
                if (pending->second.timer.expiry() <=
                    std::chrono::steady_clock::now()) {
                    self->complete_request(timeout_response(id));
                    return false;
                }
                return true;
            });
    } catch (const std::exception &error) {
        complete_request(failed_response(id, "transport", error.what()));
    } catch (...) {
        complete_request(
            failed_response(id, "transport", "could not send BiDi command"));
    }
}

void BiDiSession::complete_request(
    ParsedResponse response,
    std::optional<std::chrono::steady_clock::time_point> received_at) {
    auto entry = pending_responses_.extract(response.id);
    if (entry.empty()) {
        return;
    }

    auto &pending = entry.mapped();
    if (received_at && *received_at >= pending.timer.expiry()) {
        response = timeout_response(response.id);
    }
    boost::system::error_code ignored;
    pending.timer.cancel(ignored);
    pending.stop_callback.reset();
    response.method = std::move(pending.method);
    response.trace_id = std::move(pending.trace_id);
    response.trace_location = pending.trace_location;
    response.latency = std::chrono::steady_clock::now() - pending.start;
    pending_count_.store(pending_responses_.size(), std::memory_order_relaxed);

    if (is_subscription_command(response.method)) {
        if (response.is_success) {
            if (response.method == ids::methods::session_subscribe) {
                if (const auto *id =
                        string_field(response.result, "subscription");
                    id && !id->empty()) {
                    remote_subscriptions_.emplace(*id);
                }
            } else {
                for (const auto &id : pending.unsubscribe_ids) {
                    remote_subscriptions_.erase(id);
                }
            }
        }
        if (--pending_subscription_commands_ == 0 && subscription_drain_) {
            subscription_drain_->cancel(ignored);
        }
    }

    if (pending.handler) {
        net::post(executor_, [keep_alive = shared_from_this(),
                              handler = std::move(pending.handler),
                              response = std::move(response)]() mutable {
            handler(std::move(response));
        });
    }

    notify_drained();
}

void BiDiSession::fail_pending(std::string_view code,
                               std::string_view message) {
    while (!pending_responses_.empty()) {
        complete_request(
            failed_response(pending_responses_.begin()->first, code, message));
    }
}

void BiDiSession::begin_shutdown(std::string_view cancellation_code) {
    if (std::exchange(shutdown_requested_, true)) {
        return;
    }
    cancel_retries();
    for (auto current = pending_responses_.begin();
         current != pending_responses_.end();) {
        const auto entry = current++;
        if (!entry->second.shutdown_command &&
            !is_subscription_command(entry->second.method)) {
            complete_request(failed_response(entry->first, cancellation_code,
                                             "session disconnecting"));
        }
    }
}

auto BiDiSession::quiesce(std::shared_ptr<BiDiSession> self)
    -> net::awaitable<void> {
    self->begin_shutdown("cancelled");
    co_return;
}

void BiDiSession::cancel_retries() {
    auto stop = std::exchange(retry_stop_, std::stop_source{});
    stop.request_stop();
}

auto BiDiSession::has_pending_operations() const -> bool {
    return !pending_responses_.empty() || active_composed_operations_ != 0 ||
           !topology_waiters_.empty();
}

void BiDiSession::complete_composed_operation() {
    assert(active_composed_operations_ != 0);
    --active_composed_operations_;
    notify_drained();
}

void BiDiSession::notify_drained() {
    if (has_pending_operations()) {
        return;
    }
    for (const auto &waiter : drain_waiters_) {
        boost::system::error_code ignored;
        waiter->cancel(ignored);
    }
}

auto BiDiSession::send_command_awaitable(std::string_view method,
                                         boost::json::object params,
                                         std::chrono::milliseconds timeout,
                                         std::source_location loc)
    -> net::awaitable<ParsedResponse> {
    return await_command(
        shared_from_this(), std::string(method),
        boost::json::object(std::move(params), boost::json::storage_ptr{}),
        timeout, loc, false);
}

auto BiDiSession::send_cleanup_command(std::string_view method,
                                       boost::json::object params,
                                       std::chrono::milliseconds timeout,
                                       std::source_location loc)
    -> net::awaitable<ParsedResponse> {
    return await_command(
        shared_from_this(), std::string(method),
        boost::json::object(std::move(params), boost::json::storage_ptr{}),
        timeout, loc, true);
}

auto BiDiSession::await_command(std::shared_ptr<BiDiSession> self,
                                std::string method, boost::json::object params,
                                std::chrono::milliseconds timeout,
                                std::source_location loc, bool shutdown_command)
    -> net::awaitable<ParsedResponse> {
    auto result = asyncx::Async<ParsedResponse>::make(self->executor_);
    self->queue_command(
        std::move(method), std::move(params),
        [result](ParsedResponse response) {
            result.fulfill(std::move(response));
        },
        timeout, loc, result.get_stop_token(), shutdown_command);
    co_return co_await result(net::use_awaitable_t<>{});
}

void BiDiSession::observe_event(std::string method, EventHandler handler) {
    net::post(executor_, [self = shared_from_this(), method = std::move(method),
                          handler = std::move(handler)]() mutable {
        if (!self->disconnecting_) {
            self->event_handlers_[method].push_back(
                {std::make_shared<EventHandler>(std::move(handler))});
        }
    });
}

auto BiDiSession::subscribe_group(boost::json::object params,
                                  std::source_location loc)
    -> asyncx::Async<Subscription> {
    using Result = asyncx::Async<Subscription>;
    return Result::defer(
        executor_,
        [self = shared_from_this(),
         params =
             boost::json::object(std::move(params), boost::json::storage_ptr{}),
         loc](Result result) {
            const auto stop = result.get_stop_token();
            if (stop.stop_requested()) {
                result.fail(
                    net::error::make_error_code(net::error::operation_aborted));
                return;
            }
            self->send_command(
                "session.subscribe", params,
                [weak = self->weak_from_this(), result, stop, loc,
                 cancellation = cancel_subscription_wait(result)](
                    ParsedResponse response) mutable {
                    cancellation.reset();
                    auto session = weak.lock();
                    const auto *id =
                        string_field(response.result, "subscription");
                    if (!session || !response.is_success || !id ||
                        id->empty()) {
                        if (stop.stop_requested()) {
                            result.fail(net::error::make_error_code(
                                net::error::operation_aborted));
                            return;
                        }
                        result.fail(std::make_exception_ptr(std::runtime_error(
                            "session.subscribe failed: " +
                            (response.is_success
                                 ? std::string("invalid subscription ID or "
                                               "closed session")
                                 : response.error_message))));
                        return;
                    }

                    Subscription subscription;
                    subscription.session_ = session;
                    subscription.subscription_id_ = *id;
                    subscription.loc_ = loc;
                    subscription.active_ = true;
                    if (stop.stop_requested() || session->disconnecting_ ||
                        session->shutdown_requested_) {
                        subscription.cancel();
                        result.fail(net::error::make_error_code(
                            net::error::operation_aborted));
                        return;
                    }
                    result.fulfill(std::move(subscription));
                },
                kDefaultTimeout, loc);
        },
        loc);
}

auto BiDiSession::subscribe_event(std::string_view event_method,
                                  EventHandler handler,
                                  std::source_location loc)
    -> asyncx::Async<std::shared_ptr<Subscription>> {
    using Result = asyncx::Async<std::shared_ptr<Subscription>>;
    return Result::defer(
        executor_,
        [self = shared_from_this(), method = std::string(event_method),
         handler = std::move(handler), loc](Result result) mutable {
            auto sub = std::make_shared<Subscription>();
            sub->session_ = self;
            sub->method_ = std::move(method);
            sub->handler_ptr_ =
                std::make_shared<EventHandler>(std::move(handler));
            sub->set_source_location(loc);

            net::dispatch(self->executor_, [self, sub, result, loc] {
                if (self->disconnecting_ || self->shutdown_requested_ ||
                    result.get_stop_token().stop_requested()) {
                    result.fail(net::error::make_error_code(
                        net::error::operation_aborted));
                    return;
                }

                const auto &method = sub->method_;
                if (auto it = self->active_subscriptions_.find(method);
                    it != self->active_subscriptions_.end()) {
                    self->activate_subscription(sub, it->second);
                    result.fulfill(sub);
                    return;
                }

                auto &waiters = self->subscribe_callbacks_[method];
                waiters.emplace_back(
                    [weak = self->weak_from_this(), sub, result,
                     cancellation = cancel_subscription_wait(result)](
                        const ParsedResponse &response,
                        const std::string &subscription_id) mutable {
                        cancellation.reset();
                        if (result.get_stop_token().stop_requested()) {
                            result.fail(net::error::make_error_code(
                                net::error::operation_aborted));
                            return;
                        }
                        if (auto session = weak.lock();
                            session && !session->disconnecting_ &&
                            !session->shutdown_requested_ &&
                            !subscription_id.empty()) {
                            session->activate_subscription(sub,
                                                           subscription_id);
                            result.fulfill(sub);
                            return;
                        }
                        result.fail(std::make_exception_ptr(
                            std::runtime_error("session.subscribe failed: " +
                                               response.error_message)));
                    });
                if (waiters.size() != 1) {
                    return;
                }

                self->send_command(
                    "session.subscribe",
                    boost::json::object{
                        {"events", boost::json::array({method})}},
                    [weak = self->weak_from_this(),
                     method](ParsedResponse response) {
                        if (auto session = weak.lock()) {
                            session->complete_subscribe(method,
                                                        std::move(response));
                        }
                    },
                    kDefaultTimeout, loc);
            });
        },
        loc);
}

void BiDiSession::activate_subscription(
    const std::shared_ptr<Subscription> &sub, const std::string &id) {
    sub->subscription_id_ = id;
    active_subscriptions_.try_emplace(sub->method_, id);
    event_handlers_[sub->method_].push_back({sub->handler_ptr_, true});
    sub->active_ = true;
}

void BiDiSession::complete_subscribe(const std::string &method,
                                     ParsedResponse response) {
    auto waiters = subscribe_callbacks_.extract(method);
    if (waiters.empty()) {
        return;
    }
    std::string id;
    if (response.is_success) {
        if (const auto *value = response.result.if_contains("subscription")) {
            if (const auto *value_id = value->if_string()) {
                id = *value_id;
            }
        }
        if (id.empty()) {
            response.error_message = "invalid subscription ID";
        }
    }
    for (auto &waiter : waiters.mapped()) {
        waiter(response, id);
    }
    if (!disconnecting_ && !shutdown_requested_ && !id.empty() &&
        !active_subscriptions_.contains(method)) {
        send_unsubscribe(std::move(id), response.trace_location);
    }
}

auto BiDiSession::subscribe_event_awaitable(std::string event_method,
                                            EventHandler handler,
                                            std::source_location loc)
    -> net::awaitable<Subscription> {
    return await_subscribe(shared_from_this(), std::move(event_method),
                           std::move(handler), loc);
}

auto BiDiSession::await_subscribe(std::shared_ptr<BiDiSession> self,
                                  std::string event_method,
                                  EventHandler handler,
                                  std::source_location loc)
    -> net::awaitable<Subscription> {
    auto subscription = co_await self->subscribe_event(
        event_method, std::move(handler), loc)(net::use_awaitable_t<>{});
    co_return std::move(*subscription);
}

auto BiDiSession::subscribe_event_async(std::string event_method,
                                        EventHandler handler,
                                        std::source_location loc)
    -> asyncx::Async<std::shared_ptr<Subscription>> {
    return subscribe_event(event_method, std::move(handler), loc);
}

void BiDiSession::unsubscribe_event(const std::string &event_method,
                                    std::source_location loc) {
    net::dispatch(executor_, [self = shared_from_this(), event_method, loc] {
        self->unregister_event_listener(event_method, {}, loc);
    });
}

void BiDiSession::unregister_event_listener(
    const std::string &method, const std::shared_ptr<EventHandler> &callback,
    std::source_location loc) {
    auto registered = event_handlers_.find(method);
    if (registered == event_handlers_.end()) {
        return;
    }

    auto &listeners = registered->second;
    auto listener = std::find_if(
        listeners.rbegin(), listeners.rend(), [&](const EventListener &entry) {
            return callback ? entry.handler == callback : entry.subscribed;
        });
    if (listener == listeners.rend()) {
        return;
    }

    const bool subscribed = listener->subscribed;
    // Keep user code in the callback's destructor out of the registry update.
    [[maybe_unused]] auto removed_handler = std::move(listener->handler);
    listeners.erase(std::prev(listener.base()));
    const bool last_subscriber =
        subscribed &&
        std::ranges::none_of(listeners, &EventListener::subscribed);
    if (listeners.empty()) {
        event_handlers_.erase(registered);
    }
    if (last_subscriber && !disconnecting_ && !shutdown_requested_) {
        auto active = active_subscriptions_.extract(method);
        if (!active.empty()) {
            send_unsubscribe(std::move(active.mapped()), loc);
        }
    }
}

auto BiDiSession::subscribe_event_scoped(
    const std::string &event_method, const std::vector<std::string> &contexts,
    EventHandler handler, std::source_location loc) -> Subscription {
    auto sub = make_scoped_subscription(event_method, contexts,
                                        std::move(handler), loc);
    sub.active_ = true;
    net::dispatch(executor_, [self = shared_from_this(),
                              scope = Scope{event_method, *sub.contexts_},
                              callback = sub.handler_ptr_, loc] {
        self->register_scoped(scope, ScopedListener{callback, {}}, loc);
    });
    return sub;
}

auto BiDiSession::make_scoped_subscription(std::string method,
                                           std::vector<std::string> contexts,
                                           EventHandler handler,
                                           std::source_location loc)
    -> Subscription {
    std::ranges::sort(contexts);
    auto duplicates = std::ranges::unique(contexts);
    contexts.erase(duplicates.begin(), duplicates.end());
    Subscription sub;
    sub.session_ = weak_from_this();
    sub.method_ = std::move(method);
    sub.contexts_ = std::move(contexts);
    sub.handler_ptr_ = std::make_shared<EventHandler>(std::move(handler));
    sub.loc_ = loc;
    return sub;
}

auto BiDiSession::subscribe_event_scoped_async(
    std::string_view event_method, std::vector<std::string> contexts,
    EventHandler handler, std::source_location loc)
    -> asyncx::Async<std::shared_ptr<Subscription>> {
    if (contexts.empty()) {
        return subscribe_event(event_method, std::move(handler), loc);
    }
    using Task = asyncx::Async<std::shared_ptr<Subscription>>;
    return Task::defer(
        executor_,
        [self = shared_from_this(), method = std::string(event_method),
         contexts = std::move(contexts), handler = std::move(handler),
         loc](Task result) mutable {
            auto sub =
                std::make_shared<Subscription>(self->make_scoped_subscription(
                    std::move(method), std::move(contexts), std::move(handler),
                    loc));
            net::dispatch(self->executor_, [self, sub, result, loc] {
                const auto stop = result.get_stop_token();
                if (stop.stop_requested()) {
                    result.fail(net::error::make_error_code(
                        net::error::operation_aborted));
                    return;
                }
                self->register_scoped(
                    Scope{sub->method_, *sub->contexts_},
                    ScopedListener{
                        sub->handler_ptr_,
                        [sub, result, stop,
                         cancellation = cancel_subscription_wait(result)](
                            std::string_view id,
                            std::string_view error) mutable {
                            cancellation.reset();
                            if (stop.stop_requested()) {
                                result.fail(net::error::make_error_code(
                                    net::error::operation_aborted));
                                return false;
                            } else if (!id.empty()) {
                                sub->subscription_id_ = id;
                                sub->active_ = true;
                                result.fulfill(sub);
                                return true;
                            } else {
                                result.fail(
                                    std::make_exception_ptr(std::runtime_error(
                                        "session.subscribe failed: " +
                                        std::string(error))));
                                return false;
                            }
                        }},
                    loc);
            });
        },
        loc);
}

void BiDiSession::register_scoped(const Scope &scope, ScopedListener listener,
                                  std::source_location loc) {
    if (disconnecting_ || shutdown_requested_) {
        if (listener.confirm) {
            listener.confirm({}, "session disconnecting");
        }
        return;
    }
    if (scope.second.empty()) {
        event_handlers_[scope.first].push_back({std::move(listener.handler)});
        return;
    }

    auto [record, created] = scoped_subscriptions_.try_emplace(scope);
    auto &subscription = record->second;
    if (!subscription.id.empty() && listener.confirm) {
        auto confirm = std::exchange(listener.confirm, {});
        if (confirm(subscription.id, {})) {
            subscription.listeners.push_back(std::move(listener));
        }
    } else {
        subscription.listeners.push_back(std::move(listener));
    }
    if (!created) {
        return;
    }

    ensure_context_topology(
        [weak = weak_from_this(), scope, loc](bool success,
                                              std::string_view error) {
            if (auto self = weak.lock()) {
                if (success) {
                    self->start_scoped_subscription(scope, loc);
                } else {
                    self->complete_scoped(
                        scope, failed_response(0, "context_topology", error),
                        loc);
                }
            }
        },
        loc);
}

void BiDiSession::start_scoped_subscription(const Scope &scope,
                                            std::source_location loc) {
    auto record = scoped_subscriptions_.find(scope);
    if (record == scoped_subscriptions_.end()) {
        return;
    }
    if (record->second.listeners.empty()) {
        scoped_subscriptions_.erase(record);
        return;
    }
    boost::json::array contexts;
    for (const auto &context : scope.second) {
        contexts.emplace_back(context);
    }
    start_command(
        "session.subscribe",
        boost::json::object{{"events", boost::json::array{scope.first}},
                            {"contexts", std::move(contexts)}},
        [weak = weak_from_this(), scope, loc](ParsedResponse response) {
            if (auto self = weak.lock()) {
                self->complete_scoped(scope, std::move(response), loc);
            }
        },
        kDefaultTimeout, loc, {});
}

void BiDiSession::complete_scoped(const Scope &scope, ParsedResponse response,
                                  std::source_location loc) {
    auto record = scoped_subscriptions_.find(scope);
    if (record == scoped_subscriptions_.end()) {
        return;
    }
    const auto *id = string_field(response.result, "subscription");
    if (!response.is_success || !id || id->empty()) {
        auto listeners = std::move(record->second.listeners);
        scoped_subscriptions_.erase(record);
        const auto message = response.is_success
                                 ? std::string_view("invalid subscription ID")
                                 : std::string_view(response.error_message);
        for (auto &listener : listeners) {
            if (listener.confirm) {
                listener.confirm({}, message);
            }
        }
        bidi::logging::log_error("session.subscribe failed for scoped event " +
                                 scope.first + ": " + std::string(message));
        return;
    }

    record->second.id = *id;
    const bool closing = disconnecting_ || shutdown_requested_;
    for (auto &listener : record->second.listeners) {
        if (auto confirm = std::exchange(listener.confirm, {})) {
            const bool accepted = closing ? confirm({}, "session disconnecting")
                                          : confirm(record->second.id, {});
            if (!accepted) {
                listener.handler.reset();
            }
        }
    }
    std::erase_if(record->second.listeners, [](const ScopedListener &listener) {
        return !listener.handler;
    });
    if (!closing && record->second.listeners.empty()) {
        send_unsubscribe(std::move(record->second.id), loc);
        scoped_subscriptions_.erase(record);
    }
}

void BiDiSession::unsubscribe_event_scoped(
    const std::string &event_method, const std::vector<std::string> &contexts,
    std::source_location loc) {
    auto normalized = contexts;
    std::ranges::sort(normalized);
    auto duplicates = std::ranges::unique(normalized);
    normalized.erase(duplicates.begin(), duplicates.end());
    net::dispatch(executor_,
                  [self = shared_from_this(), loc,
                   scope = Scope{event_method, std::move(normalized)}] {
                      self->unregister_scoped(scope, {}, loc);
                  });
}

void BiDiSession::unregister_scoped(
    const Scope &scope, const std::shared_ptr<EventHandler> &callback,
    std::source_location loc) {
    if (scope.second.empty()) {
        if (callback) {
            unregister_event_listener(scope.first, callback, loc);
        }
        return;
    }

    auto record = scoped_subscriptions_.find(scope);
    if (record == scoped_subscriptions_.end()) {
        return;
    }
    auto &listeners = record->second.listeners;
    if (listeners.empty()) {
        return;
    }
    const auto listener = callback ? std::ranges::find(listeners, callback,
                                                       &ScopedListener::handler)
                                   : std::prev(listeners.end());
    if (listener != listeners.end()) {
        auto confirm = std::move(listener->confirm);
        listeners.erase(listener);
        if (confirm) {
            confirm({}, "subscription released before confirmation");
        }
    }

    if (!disconnecting_ && !shutdown_requested_ && listeners.empty() &&
        !record->second.id.empty()) {
        send_unsubscribe(std::move(record->second.id), loc);
        scoped_subscriptions_.erase(record);
    }
}

void BiDiSession::send_unsubscribe(std::string id, std::source_location loc) {
    if (disconnecting_) {
        return;
    }
    start_command("session.unsubscribe",
                  boost::json::object{
                      {"subscriptions", boost::json::array{std::move(id)}}},
                  [](const ParsedResponse &response) {
                      if (!response.is_success) {
                          bidi::logging::log_error(
                              "session.unsubscribe failed: " +
                              response.error_message);
                      }
                  },
                  kDefaultTimeout, loc, {});
}

void BiDiSession::ensure_context_topology(TopologyCompletion completion,
                                          std::source_location loc) {
    if (disconnecting_ || shutdown_requested_) {
        completion(false, "session disconnecting");
        return;
    }
    if (context_topology_ready_) {
        completion(true, {});
        return;
    }
    topology_waiters_.push_back(std::move(completion));
    if (topology_waiters_.size() != 1) {
        return;
    }

    send_command(
        "session.subscribe",
        boost::json::object{
            {"events", boost::json::array{ids::events::bc_contextCreated,
                                          ids::events::bc_contextDestroyed}}},
        [weak = weak_from_this(), loc](ParsedResponse response) {
            auto self = weak.lock();
            if (!self) {
                return;
            }
            const auto *id = string_field(response.result, "subscription");
            if (!response.is_success || !id || id->empty()) {
                self->finish_context_topology(
                    false,
                    response.is_success
                        ? std::string_view("invalid lifecycle subscription ID")
                        : std::string_view(response.error_message));
                return;
            }

            self->context_changes_.emplace();
            self->send_command(
                ids::methods::bc_getTree, {},
                [weak, subscription = std::string(*id)](ParsedResponse tree) {
                    if (auto session = weak.lock()) {
                        session->complete_context_topology(subscription, tree);
                    }
                },
                kDefaultTimeout, loc);
        },
        kDefaultTimeout, loc);
}

auto BiDiSession::await_context_topology(std::source_location loc)
    -> net::awaitable<void> {
    using Task = asyncx::Async<void>;
    return Task::defer(
        executor_,
        [self = shared_from_this(), loc](Task result) {
            net::dispatch(self->executor_, [self, result, loc] {
                self->ensure_context_topology(
                    [result](bool success, std::string_view error) {
                        if (success) {
                            result.fulfill();
                        } else {
                            result.fail(
                                std::make_exception_ptr(std::runtime_error(
                                    "Could not track browsing contexts: " +
                                    std::string(error))));
                        }
                    },
                    loc);
            });
        },
        loc)();
}

void BiDiSession::complete_context_topology(std::string id,
                                            const ParsedResponse &response) {
    const auto *value = response.result.if_contains("contexts");
    const auto *contexts = value ? value->if_array() : nullptr;
    const bool closing = disconnecting_ || shutdown_requested_;
    if (closing || !response.is_success || !contexts || !context_changes_) {
        if (!closing && remote_subscriptions_.contains(id)) {
            send_unsubscribe(std::move(id), response.trace_location);
        }
        finish_context_topology(
            false, response.is_success
                       ? std::string_view(
                             "invalid browsing context tree or closed session")
                       : std::string_view(response.error_message));
        return;
    }

    context_parents_.clear();
    auto load = [this](auto &load_children, const boost::json::array &tree,
                       std::string_view parent) -> void {
        for (const auto &entry : tree) {
            const auto *context = entry.if_object();
            const auto *key =
                context ? string_field(*context, "context") : nullptr;
            if (!key || key->empty()) {
                continue;
            }
            context_parents_.insert_or_assign(std::string(*key),
                                              std::string(parent));
            const auto *children = context->if_contains("children");
            if (const auto *array = children ? children->if_array() : nullptr) {
                load_children(load_children, *array, *key);
            }
        }
    };
    load(load, *contexts, {});

    // Apply lifecycle changes received while the snapshot was in flight. IDs
    // identify a single context lifetime, including its descendants at removal.
    for (const auto &[context, parent] : *context_changes_) {
        if (parent) {
            context_parents_.insert_or_assign(context, *parent);
        }
    }
    for (const auto &[context, parent] : *context_changes_) {
        if (!parent) {
            remove_context_subtree(context);
        }
    }
    finish_context_topology(true, {});
}

void BiDiSession::finish_context_topology(bool success,
                                          std::string_view error) {
    context_topology_ready_ = success;
    context_changes_.reset();
    auto waiters = std::exchange(topology_waiters_, {});
    for (auto &waiter : waiters) {
        waiter(success, error);
    }
    notify_drained();
}

void BiDiSession::update_context_topology(const ParsedEvent &event) {
    const bool created = event.method == ids::events::bc_contextCreated;
    if (!created && event.method != ids::events::bc_contextDestroyed) {
        return;
    }
    const auto *id = string_field(event.params, "context");
    if (!id || id->empty()) {
        return;
    }
    const auto context = std::string(*id);
    std::optional<std::string> parent;
    if (created) {
        const auto *parent_id = string_field(event.params, "parent");
        parent = parent_id ? std::string(*parent_id) : std::string{};
        context_parents_.insert_or_assign(context, *parent);
    } else {
        remove_context_subtree(context);
    }
    if (context_changes_) {
        context_changes_->insert_or_assign(context, std::move(parent));
    }
}

void BiDiSession::remove_context_subtree(std::string_view context) {
    std::vector<std::string_view> descendants;
    for (const auto &[id, parent] : context_parents_) {
        auto current = std::string_view(id);
        for (std::size_t depth = 0; depth <= context_parents_.size(); ++depth) {
            if (current == context) {
                descendants.push_back(id);
                break;
            }
            auto found = context_parents_.find(current);
            if (found == context_parents_.end() || found->second.empty()) {
                break;
            }
            current = found->second;
        }
    }
    for (const auto id : descendants) {
        context_parents_.erase(context_parents_.find(id));
    }
}

auto BiDiSession::top_level_context(std::string_view context) const
    -> std::string_view {
    auto current = context;
    for (std::size_t depth = 0; depth <= context_parents_.size(); ++depth) {
        auto child = context_parents_.find(current);
        if (child == context_parents_.end() || child->second.empty()) {
            return current;
        }
        current = child->second;
    }
    return context;
}

auto BiDiSession::context_matches(std::string_view context,
                                  const std::vector<std::string> &scope) const
    -> bool {
    const auto root = top_level_context(context);
    return std::ranges::any_of(scope, [this, root](const std::string &allowed) {
        return top_level_context(allowed) == root;
    });
}

auto BiDiSession::listeners_for(const ParsedEvent &event)
    -> std::vector<std::shared_ptr<EventHandler>> {
    std::vector<std::shared_ptr<EventHandler>> listeners;
    if (auto global = event_handlers_.find(event.method);
        global != event_handlers_.end()) {
        listeners.reserve(global->second.size());
        for (const auto &listener : global->second) {
            listeners.push_back(listener.handler);
        }
    }

    const auto *context = string_field(event.params, "context");
    if (!context) {
        if (const auto *source = event.params.if_contains("source")) {
            if (const auto *source_object = source->if_object()) {
                context = string_field(*source_object, "context");
            }
        }
    }
    if (!context) {
        return listeners;
    }

    for (auto record = scoped_subscriptions_.lower_bound({event.method, {}});
         record != scoped_subscriptions_.end() &&
         record->first.first == event.method;
         ++record) {
        if (!record->second.id.empty() &&
            context_matches(*context, record->first.second)) {
            for (const auto &listener : record->second.listeners) {
                listeners.push_back(listener.handler);
            }
        }
    }
    return listeners;
}

/// @brief Remove handler from event list (thread-safe via strand)
/// @param method BiDi event method name
/// @param handler_ptr Shared pointer to handler being removed
/// @note CRITICAL: Must be called from strand context for thread-safety
/// @note Removes empty method entries to avoid memory leaks
void BiDiSession::remove_handler_from_event_list_unsafe(
    const std::string &method,
    const std::shared_ptr<EventHandler> &handler_ptr) {
    if (handler_ptr) {
        unregister_event_listener(method, handler_ptr,
                                  std::source_location::current());
    }
}

// ================= Subscription RAII =================

auto BiDiSession::Subscription::operator=(Subscription &&other) noexcept
    -> Subscription & {
    if (this != &other) {
        cancel();
        session_ = std::move(other.session_);
        method_ = std::move(other.method_);
        contexts_ = std::move(other.contexts_);
        handler_ptr_ = std::move(other.handler_ptr_);
        subscription_id_ = std::move(other.subscription_id_);
        loc_ = other.loc_;
        active_ = other.active_;
        other.active_ = false;
    }
    return *this;
}

BiDiSession::Subscription::Subscription(Subscription &&other) noexcept
    : session_(std::move(other.session_)), method_(std::move(other.method_)),
      contexts_(std::move(other.contexts_)),
      handler_ptr_(std::move(other.handler_ptr_)),
      subscription_id_(std::move(other.subscription_id_)), loc_(other.loc_),
      active_(other.active_) {
    other.active_ = false;
}

BiDiSession::Subscription::~Subscription() noexcept {
    try {
        cancel();
    } catch (const std::exception &e) {
        bidi::logging::log_error(
            std::format("~BiDiSession::Subscription exception: {}", e.what()));
    } catch (...) {
        bidi::logging::log_error(
            "~BiDiSession::Subscription unknown exception");
    }
}

void BiDiSession::Subscription::cancel() noexcept {
    try {
        if (!active_) {
            return;
        }
        active_ = false;

        if (auto session_shared = session_.lock()) {
            auto method = std::move(method_);
            auto handler_ptr = std::move(handler_ptr_);
            auto contexts = std::move(contexts_);
            try {
                net::post(
                    session_shared->get_executor(),
                    [weak = session_, method = std::move(method),
                     handler_ptr = std::move(handler_ptr),
                     contexts = std::move(contexts), id = subscription_id_,
                     loc = loc_]() mutable {
                        auto session = weak.lock();
                        if (!session) {
                            return;
                        }
                        if (!handler_ptr && !id.empty()) {
                            if (!session->disconnecting_ &&
                                !session->shutdown_requested_ &&
                                session->remote_subscriptions_.contains(id)) {
                                session->send_unsubscribe(std::move(id), loc);
                            }
                        } else if (contexts) {
                            session->unregister_scoped(
                                {std::move(method), std::move(*contexts)},
                                handler_ptr, loc);
                        } else {
                            session->unregister_event_listener(
                                method, handler_ptr, loc);
                        }
                    });
            } catch (const std::exception &e) {
                bidi::logging::log_error(
                    std::string(
                        "BiDiSession::Subscription::cancel post exception: ") +
                    e.what());
            } catch (...) {
                bidi::logging::log_error(
                    "BiDiSession::Subscription::cancel post unknown exception");
            }
        }
    } catch (const std::exception &e) {
        bidi::logging::log_error(std::format(
            "BiDiSession::Subscription::cancel exception: {}", e.what()));
    } catch (...) {
        bidi::logging::log_error(
            "BiDiSession::Subscription::cancel unknown exception");
    }
}

namespace {

void dispatch_event(
    const ParsedEvent &event,
    const std::vector<std::shared_ptr<BiDiSession::EventHandler>> &listeners) {
    std::size_t handler_count = 0;
    for (const auto &cb_ptr : listeners) {
        if (cb_ptr && *cb_ptr) {
            try {
                (*cb_ptr)(event);
                handler_count++;
            } catch (const std::exception &e) {
                bidi::logging::log_error(
                    std::format("Event handler exception for {}: {}",
                                event.method, e.what()));
            } catch (...) {
                bidi::logging::log_error(std::format(
                    "Event handler unknown exception for {}", event.method));
            }
        }
    }

    bidi::logging::log_info(std::format("Dispatched event {} to {} handler(s)",
                                        event.method, handler_count));
}

} // anonymous namespace

void BiDiSession::on_message(const std::string &payload) {
    const auto received_at = std::chrono::steady_clock::now();
    boost::system::error_code ec;
    auto value = boost::json::parse(payload, ec);
    if (ec || !value.is_object()) {
        bidi::logging::log_error(
            "Invalid JSON object received from BiDi transport", ec);
        return;
    }

    auto &object = value.as_object();
    switch (classify(object)) {
    case MessageKind::Response:
        if (auto response = response_from_object(object)) {
            if (response->has_id) {
                response->raw_json = payload;
                complete_request(std::move(*response), received_at);
            } else {
                bidi::logging::log_error("Uncorrelated BiDi error: " +
                                         response->error_message);
            }
            return;
        }
        bidi::logging::log_error("Invalid BiDi response ID");
        return;

    case MessageKind::Event:
        if (disconnecting_) {
            return;
        }
        if (auto event = event_from_object(object)) {
            if (event->method == ids::events::bc_contextCreated) {
                update_context_topology(*event);
            }
            auto listeners = listeners_for(*event);
            if (event->method == ids::events::bc_contextDestroyed) {
                update_context_topology(*event);
            }
            dispatch_event(*event, listeners);
        } else {
            bidi::logging::log_error("Invalid BiDi event envelope");
        }
        return;

    case MessageKind::Unknown:
    case MessageKind::Command:
        if (auto id = wire_id(object.if_contains("id"))) {
            auto response =
                failed_response(*id, "protocol_error", "invalid response type");
            response.raw_json = payload;
            complete_request(std::move(response), received_at);
            return;
        }
        break;
    }
    bidi::logging::log_error("Unexpected message received from BiDi transport");
}

void BiDiSession::on_error(const boost::system::error_code &error_code) {
    bidi::logging::log_error("BiDi WebSocket error", error_code, nullptr);
    disconnecting_ = true;
    cancel_retries();
    fail_pending("websocket_error", error_code.message());
}

auto BiDiSession::take_subscriptions() -> boost::json::array {
    boost::json::array ids;
    finish_context_topology(false, "session disconnecting");
    for (auto &[scope, subscription] : scoped_subscriptions_) {
        for (auto &listener : subscription.listeners) {
            if (listener.confirm) {
                listener.confirm({}, "session disconnecting");
            }
        }
    }
    for (const auto &id : remote_subscriptions_) {
        ids.emplace_back(id);
    }
    remote_subscriptions_.clear();
    active_subscriptions_.clear();
    scoped_subscriptions_.clear();
    event_handlers_.clear();
    context_parents_.clear();
    context_topology_ready_ = false;
    return ids;
}

auto BiDiSession::shutdown(std::shared_ptr<BiDiSession> self)
    -> net::awaitable<boost::system::error_code> {
    co_await net::this_coro::reset_cancellation_state(
        net::disable_cancellation());
    if (self->shutdown_result_) {
        co_return *self->shutdown_result_;
    }

    struct ShutdownWait {
        explicit ShutdownWait(const net::any_io_executor &executor)
            : signal(executor, net::steady_timer::time_point::max()) {}

        void finish(boost::system::error_code ec) {
            error = ec;
            boost::system::error_code ignored;
            // Completion can occur before the coroutine starts waiting.
            signal.expires_at(net::steady_timer::clock_type::now(), ignored);
        }

        net::steady_timer signal;
        boost::system::error_code error;
    };

    boost::system::error_code shutdown_ec;
    if (self->shutdown_running_) {
        auto waiter = std::make_shared<net::steady_timer>(
            self->executor_, net::steady_timer::time_point::max());
        self->shutdown_waiters_.push_back(waiter);
        co_await waiter->async_wait(
            net::redirect_error(net::use_awaitable_t<>{}, shutdown_ec));
        co_return self->shutdown_result_.value_or(shutdown_ec);
    }

    self->shutdown_running_ = true;
    try {
        // Subscription confirmations can be read after admission of ordinary
        // commands has closed. Capture their IDs before closing the transport.
        if (!self->disconnecting_ &&
            self->pending_subscription_commands_ != 0) {
            self->subscription_drain_.emplace(self->executor_,
                                              std::chrono::seconds(2));
            boost::system::error_code wait_error;
            co_await self->subscription_drain_->async_wait(
                net::redirect_error(net::use_awaitable_t<>{}, wait_error));
            self->subscription_drain_.reset();
            if (self->pending_subscription_commands_ != 0) {
                shutdown_ec = net::error::timed_out;
            }
        }
        if (self->active_composed_operations_ != 0) {
            co_await await_drain(self, std::chrono::seconds(2));
        }
        const bool connection_failed =
            std::exchange(self->disconnecting_, true);
        self->fail_pending("shutdown", "session disconnecting");
        auto ids = self->take_subscriptions();
        if (!connection_failed && !ids.empty()) {
            auto wait = std::make_shared<ShutdownWait>(self->executor_);
            self->start_command(
                "session.unsubscribe",
                boost::json::object{{"subscriptions", std::move(ids)}},
                [weak = std::weak_ptr(wait)](ParsedResponse response) {
                    if (auto operation = weak.lock()) {
                        boost::system::error_code ec;
                        if (!response.is_success) {
                            ec = response.timeout_expired
                                     ? net::error::timed_out
                                     : make_error_code(
                                           boost::system::errc::io_error);
                            bidi::logging::log_error(
                                "Could not unsubscribe during BiDi shutdown: " +
                                response.error_message);
                        }
                        operation->finish(ec);
                    }
                },
                std::chrono::seconds(2), std::source_location::current(), {},
                true);
            boost::system::error_code ignored;
            co_await wait->signal.async_wait(
                net::redirect_error(net::use_awaitable_t<>{}, ignored));
            if (wait->error) {
                shutdown_ec = wait->error;
            }
        }
    } catch (...) {
        shutdown_ec = make_error_code(boost::system::errc::io_error);
    }

    try {
        if (self->ws_ && self->ws_->transport_->owns_connection(self.get())) {
            auto wait = std::make_shared<ShutdownWait>(self->executor_);
            self->ws_->async_close(
                [weak = std::weak_ptr(wait)](boost::system::error_code ec) {
                    if (auto close = weak.lock()) {
                        close->finish(ec);
                    }
                });

            boost::system::error_code ignored;
            co_await wait->signal.async_wait(
                net::redirect_error(net::use_awaitable_t<>{}, ignored));
            if (wait->error) {
                shutdown_ec = wait->error;
            }
        }
    } catch (...) {
        shutdown_ec = make_error_code(boost::system::errc::io_error);
    }

    self->shutdown_result_ = shutdown_ec;
    for (const auto &waiter : self->shutdown_waiters_) {
        boost::system::error_code ignored;
        waiter->cancel(ignored);
    }
    self->shutdown_waiters_.clear();
    co_return shutdown_ec;
}

void BiDiSession::disconnect() { async_disconnect(net::detached_t{}); }

auto BiDiSession::get_executor() const -> net::any_io_executor {
    return executor_;
}

auto BiDiSession::await_pending_operations_complete(
    std::chrono::milliseconds timeout) -> net::awaitable<void> {
    return net::co_spawn(executor_, await_drain(shared_from_this(), timeout),
                         net::use_awaitable_t<>{});
}

auto BiDiSession::await_drain(std::shared_ptr<BiDiSession> self,
                              std::chrono::milliseconds timeout)
    -> net::awaitable<void> {
    // Run after request registrations already queued on the strand.
    co_await net::post(self->executor_, net::use_awaitable_t<>{});
    if (!self->has_pending_operations()) {
        co_return;
    }

    auto timer = std::make_shared<net::steady_timer>(self->executor_, timeout);
    self->drain_waiters_.push_back(timer);
    struct RemoveWaiter {
        std::vector<std::shared_ptr<net::steady_timer>> &waiters;
        const std::shared_ptr<net::steady_timer> &timer;
        ~RemoveWaiter() { std::erase(waiters, timer); }
    } remove_waiter{self->drain_waiters_, timer};
    boost::system::error_code ec;
    do {
        co_await timer->async_wait(
            net::redirect_error(net::use_awaitable_t<>{}, ec));
        const auto cancellation =
            co_await net::this_coro::cancellation_state_t{};
        if (cancellation.cancelled() != net::cancellation_type::none) {
            break;
        }
    } while (ec == net::error::operation_aborted &&
             self->has_pending_operations());
    if (!ec && self->has_pending_operations()) {
        bidi::logging::log_warning(
            std::format("BiDi drain timed out with {} pending operations",
                        self->pending_responses_.size() +
                            self->active_composed_operations_ +
                            self->topology_waiters_.size()));
    }
}

} // namespace bidi::core
