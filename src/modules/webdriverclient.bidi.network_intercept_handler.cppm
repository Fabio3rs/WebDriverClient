module;

#include <cassert>

/**
 * @file webdriverclient.bidi.network_intercept_handler.cppm
 * @brief RAII handler for network request/response interception
 *
 * Provides policy-based automatic handling of network intercepts following
 * W3C WebDriver BiDi specification.
 *
 * Architecture:
 * - RAII subscription management (C.21, C.31)
 * - Policy-based dispatch (zero-cost abstraction)
 * - Move-only semantics (prevents subscription leaks)
 * - Factory pattern for async construction (F.15, C.45)
 *
 * @see https://w3c.github.io/webdriver-bidi/#module-network
 */

export module webdriverclient.bidi.network_intercept_handler;

import std;
export import webdriverclient.bidi.client;
import webdriverclient.bidi.ids;
import webdriverclient.logging;

export extern "C++" {
    namespace bidi {

    template <typename T> using Task = asyncx::Async<T>;

    // ==================== Intercept Action Enums ====================

    /**
     * @brief Action to take on intercepted request/response
     */
    enum class InterceptAction : std::uint8_t {
        Continue, // Continue with original request/response
        Provide,  // Provide custom response
        Fail,     // Fail the request
        Ignore    // Don't handle (leave for manual handling)
    };

    // ==================== Resolution Structs ====================

    /**
     * @brief Resolution for beforeRequestSent phase
     */
    struct RequestResolution {
        InterceptAction action{InterceptAction::Continue};
        std::optional<types::network::BytesValue> body;
        std::optional<std::vector<types::network::CookieHeader>> cookies;
        std::optional<std::vector<types::network::Header>> headers;
        std::optional<std::string> method;
        std::optional<std::string> url;

        auto operator==(const RequestResolution &) const -> bool = default;
    };

    /**
     * @brief Resolution for responseStarted phase
     */
    struct ResponseResolution {
        InterceptAction action{InterceptAction::Continue};
        std::optional<types::network::BytesValue> body;
        std::optional<std::vector<types::network::SetCookieHeader>> cookies;
        std::optional<types::network::AuthCredentials> credentials;
        std::optional<std::vector<types::network::Header>> headers;
        std::optional<std::string> reason_phrase;
        std::optional<std::uint64_t> status_code;

        auto operator==(const ResponseResolution &) const -> bool = default;
    };

    /**
     * @brief Resolution for authRequired phase
     */
    struct AuthResolution {
        InterceptAction action{InterceptAction::Continue};
        types::network::AuthAction auth_action{
            types::network::AuthAction::Default};
        std::optional<types::network::AuthCredentials> credentials;

        auto operator==(const AuthResolution &) const -> bool = default;
    };

    // ==================== Policy System ====================

    /**
     * @brief Predefined policies for network interception
     */
    enum class NetworkInterceptPolicy : std::uint8_t {
        ContinueAll, // Continue all requests/responses unchanged
        FailAll,     // Fail all requests
        Custom       // Use custom callbacks
    };

    // ==================== Callback Concepts (C++20) ====================

    /**
     * @brief Concept: Validates callback for beforeRequestSent phase
     *
     * Ensures callable accepts BeforeRequestSentParameters and returns
     * std::optional<RequestResolution>. Provides clear compile-time errors
     * when callback signature is incorrect.
     *
     * @tparam F Callable type to validate
     */
    template <typename F>
    concept BeforeRequestCallable = requires(
        F f, const types::network::BeforeRequestSentParameters &params) {
        { f(params) } -> std::convertible_to<std::optional<RequestResolution>>;
    };

    /**
     * @brief Concept: Validates callback for responseStarted phase
     *
     * Ensures callable accepts ResponseStartedParameters and returns
     * std::optional<ResponseResolution>.
     *
     * @tparam F Callable type to validate
     */
    template <typename F>
    concept ResponseStartedCallable =
        requires(F f, const types::network::ResponseStartedParameters &params) {
            {
                f(params)
            } -> std::convertible_to<std::optional<ResponseResolution>>;
        };

    /**
     * @brief Concept: Validates callback for authRequired phase
     *
     * Ensures callable accepts AuthRequiredParameters and returns
     * std::optional<AuthResolution>.
     *
     * @tparam F Callable type to validate
     */
    template <typename F>
    concept AuthRequiredCallable =
        requires(F f, const types::network::AuthRequiredParameters &params) {
            { f(params) } -> std::convertible_to<std::optional<AuthResolution>>;
        };

    /**
     * @brief Callback signatures for custom intercept handling
     *
     * These type aliases accept any callable matching the respective concept.
     * Use concepts above for compile-time validation.
     */
    using BeforeRequestCallback =
        std::function<std::optional<RequestResolution>(
            const types::network::BeforeRequestSentParameters &)>;

    using ResponseStartedCallback =
        std::function<std::optional<ResponseResolution>(
            const types::network::ResponseStartedParameters &)>;

    using AuthRequiredCallback = std::function<std::optional<AuthResolution>(
        const types::network::AuthRequiredParameters &)>;

    /**
     * @brief Configuration for network intercept handler
     *
     * Factory methods provide ergonomic construction (C.45).
     */
    struct NetworkInterceptConfig {
        NetworkInterceptPolicy policy{NetworkInterceptPolicy::ContinueAll};
        std::vector<types::network::InterceptPhase> phases;
        std::optional<std::vector<std::string>> contexts;
        std::optional<std::vector<types::network::UrlPattern>> url_patterns;

        // Optional callbacks override the policy when they supply a resolution.
        std::optional<BeforeRequestCallback> before_request_handler;
        std::optional<ResponseStartedCallback> response_started_handler;
        std::optional<AuthRequiredCallback> auth_required_handler;

        // Factory methods (C.45 - prefer factory functions)
        static auto continue_all(
            std::vector<types::network::InterceptPhase> phases_to_intercept =
                {types::network::InterceptPhase::BeforeRequestSent})
            -> NetworkInterceptConfig {
            return NetworkInterceptConfig{
                .policy = NetworkInterceptPolicy::ContinueAll,
                .phases = std::move(phases_to_intercept),
                .contexts = std::nullopt,
                .url_patterns = std::nullopt,
                .before_request_handler = std::nullopt,
                .response_started_handler = std::nullopt,
                .auth_required_handler = std::nullopt};
        }

        static auto fail_all(
            std::vector<types::network::InterceptPhase> phases_to_intercept =
                {types::network::InterceptPhase::BeforeRequestSent})
            -> NetworkInterceptConfig {
            return NetworkInterceptConfig{
                .policy = NetworkInterceptPolicy::FailAll,
                .phases = std::move(phases_to_intercept),
                .contexts = std::nullopt,
                .url_patterns = std::nullopt,
                .before_request_handler = std::nullopt,
                .response_started_handler = std::nullopt,
                .auth_required_handler = std::nullopt};
        }

        /**
         * @brief Create custom policy configuration with validated callbacks
         *
         * @tparam BeforeReqFn Callable for beforeRequestSent
         * (concept-validated)
         * @tparam RespStartedFn Callable for responseStarted
         * (concept-validated)
         * @tparam AuthReqFn Callable for authRequired (concept-validated)
         *
         * Concepts ensure compile-time validation of callback signatures,
         * providing clear error messages if types don't match.
         */
        template <typename BeforeReqFn = BeforeRequestCallback,
                  typename RespStartedFn = ResponseStartedCallback,
                  typename AuthReqFn = AuthRequiredCallback>
            requires(std::same_as<BeforeReqFn, BeforeRequestCallback> ||
                     BeforeRequestCallable<BeforeReqFn>) &&
                    (std::same_as<RespStartedFn, ResponseStartedCallback> ||
                     ResponseStartedCallable<RespStartedFn>) &&
                    (std::same_as<AuthReqFn, AuthRequiredCallback> ||
                     AuthRequiredCallable<AuthReqFn>)
        static auto custom(const std::vector<types::network::InterceptPhase>
                               &phases_to_intercept,
                           BeforeReqFn before_request = {},
                           RespStartedFn response_started = {},
                           AuthReqFn auth_required = {})
            -> NetworkInterceptConfig {
            return NetworkInterceptConfig{
                .policy = NetworkInterceptPolicy::Custom,
                .phases = phases_to_intercept,
                .contexts = std::nullopt,
                .url_patterns = std::nullopt,
                .before_request_handler = std::move(before_request),
                .response_started_handler = std::move(response_started),
                .auth_required_handler = std::move(auth_required)};
        }
    };

    // ==================== RAII Handler ====================

    /**
     * @brief RAII guard for network interception
     *
     * Automatically subscribes to network events, handles intercepted requests/
     * responses according to policy, and cleans up on destruction.
     *
     * Guidelines compliance:
     * - The handler stays at a stable address while subscriptions reference it.
     * - C.31: noexcept destructor (RAII cleanup)
     * - C.45: Factory method for async construction
     * - F.15: Return values over out-parameters
     *
     * Example:
     * @code
     * auto handler = co_await NetworkInterceptHandler::create(
     *     client,
     *     NetworkInterceptConfig::continue_all({
     *         InterceptPhase::BeforeRequestSent
     *     }));
     * // All matching requests automatically continued until handler destroyed
     * @endcode
     *
     * @see https://w3c.github.io/webdriver-bidi/#command-network-addIntercept
     */
    class NetworkInterceptHandler
        : public std::enable_shared_from_this<NetworkInterceptHandler> {
      public:
        /**
         * @brief Factory: Create and initialize intercept handler
         *
         * @param client BiDi client instance
         * @param config Intercept configuration with policy
         * @param loc Source location for debugging (auto-captured)
         * @return Lazy task resolving to the installed handler
         */
        [[nodiscard]] static auto create(
            std::shared_ptr<Client> client, NetworkInterceptConfig config,
            const std::source_location &loc = std::source_location::current())
            -> Task<std::shared_ptr<NetworkInterceptHandler>>;

        /**
         * @brief Explicit asynchronous cleanup hook
         *
         * Starts when the task is consumed and surfaces any cleanup failures.
         * Callers should co_await this before letting the handler go out of
         * scope to guarantee deterministic teardown.
         */
        [[nodiscard]] auto cleanup(
            const std::source_location &loc = std::source_location::current())
            -> Task<void>;

        /**
         * @brief Destructor: Remove intercept and unsubscribe
         *
         * RAII cleanup - must be noexcept (C.31)
         */
        ~NetworkInterceptHandler() noexcept;

        NetworkInterceptHandler(const NetworkInterceptHandler &) = delete;
        auto operator=(const NetworkInterceptHandler &)
            -> NetworkInterceptHandler & = delete;

        // Replace the policy and callbacks for subsequent events.
        void set_config(NetworkInterceptConfig new_config);

        /**
         * @brief Check if handler is active
         *
         * @return true if intercept is registered and subscriptions active
         */
        [[nodiscard]] auto is_active() const noexcept -> bool {
            return !intercept_id_.empty() &&
                   !cleanup_succeeded_.load(std::memory_order_acquire);
        }

        /**
         * @brief Get intercept ID
         *
         * @return Intercept identifier from network.addIntercept
         */
        [[nodiscard]] auto intercept_id() const noexcept
            -> const std::string & {
            static const std::string removed;
            return is_active() ? intercept_id_ : removed;
        }

        // Event handlers (called by helper functions during event processing)
        void handle_before_request(
            const types::network::BeforeRequestSentParameters &params);
        void handle_response_started(
            const types::network::ResponseStartedParameters &params);
        void handle_auth_required(
            const types::network::AuthRequiredParameters &params);

      private:
        // Private constructor - use factory method
        explicit NetworkInterceptHandler(std::shared_ptr<Client> client,
                                         NetworkInterceptConfig config)
            : client_(std::move(client)),
              config_(std::make_shared<const NetworkInterceptConfig>(
                  std::move(config))) {}

        static auto
        initialize(std::shared_ptr<Client> client,
                   NetworkInterceptConfig config,
                   Task<std::shared_ptr<NetworkInterceptHandler>> result,
                   std::source_location loc) -> boost::asio::awaitable<void>;
        void start_cleanup(Task<void> result, std::source_location loc);

        [[nodiscard]] auto
        matches_request(const types::network::BaseParameters &request,
                        const NetworkInterceptConfig &config) const -> bool;
        using RequestKey = std::tuple<types::network::RequestId, std::uint64_t,
                                      types::network::InterceptPhase>;
        template <class Params>
        using InterceptResolver = void (NetworkInterceptHandler::*)(
            const Params &, const RequestKey &, const NetworkInterceptConfig &);
        template <class Params>
        auto make_event_callback(types::network::InterceptPhase phase,
                                 InterceptResolver<Params> resolve)
            -> std::function<void(const boost::json::object &)>;
        struct MalformedEvent {
            types::network::BaseParameters base;
            std::exception_ptr failure;
        };
        void resolve_malformed_event(const MalformedEvent &event,
                                     const RequestKey &,
                                     const NetworkInterceptConfig &);
        template <class Params>
        void dispatch_intercept(const Params &params,
                                types::network::InterceptPhase phase,
                                InterceptResolver<Params> resolve);
        template <class Params>
        void process_intercept(const Params &params,
                               types::network::InterceptPhase phase,
                               InterceptResolver<Params> resolve,
                               std::chrono::steady_clock::time_point deadline,
                               bool cancelled_install);
        void resolve_before_request(
            const types::network::BeforeRequestSentParameters &params,
            const RequestKey &key, const NetworkInterceptConfig &config);
        void resolve_response_started(
            const types::network::ResponseStartedParameters &params,
            const RequestKey &key, const NetworkInterceptConfig &config);
        void resolve_auth_required(
            const types::network::AuthRequiredParameters &params,
            const RequestKey &key, const NetworkInterceptConfig &config);
        struct Resolution {
            boost::asio::steady_timer deadline;
            std::optional<Task<void>> attempt;
            std::uint64_t generation;
        };

        auto track_request(const RequestKey &request,
                           std::chrono::steady_clock::time_point deadline)
            -> std::optional<std::uint64_t>;
        template <class MakeTask>
        void monitor_resolution(const RequestKey &request, MakeTask make_task);
        template <class Params>
        void send_resolution(
            const RequestKey &request, std::string_view method,
            const Params &params,
            std::source_location loc = std::source_location::current());
        void finish_resolution(const RequestKey &request,
                               std::exception_ptr failure,
                               std::optional<std::uint64_t> generation = {});
        void release_request(const RequestKey &request);
        auto remove_intercept(const std::source_location &loc) -> Task<void>;
        void remember_failure(std::exception_ptr failure);
        void advance_cleanup();

        const std::shared_ptr<Client> client_;
        std::shared_ptr<const NetworkInterceptConfig> config_;
        types::network::InterceptId intercept_id_;
        bool installing_ = false;
        std::vector<
            std::move_only_function<void(NetworkInterceptHandler &, bool)>>
            pending_install_events_;
        std::vector<Task<void>> cleanup_waiters_;
        std::map<RequestKey, Resolution> resolutions_;
        // A true value identifies a release that must finish before removal.
        std::map<RequestKey, bool> releasing_;
        std::size_t releases_before_removal_ = 0;
        std::optional<std::source_location> pending_removal_;
        std::optional<std::exception_ptr> cleanup_removal_;
        std::uint64_t next_resolution_ = 1;
        std::exception_ptr resolution_failure_;

        std::vector<std::shared_ptr<core::BiDiSession::Subscription>>
            subscriptions_;

        std::atomic<bool> cleanup_succeeded_{false};
    };

    } // namespace bidi
}

extern "C++" {
namespace bidi {

template <class Params>
auto NetworkInterceptHandler::make_event_callback(
    types::network::InterceptPhase phase, InterceptResolver<Params> resolve)
    -> std::function<void(const boost::json::object &)> {
    return [weak = weak_from_this(), phase,
            resolve](const boost::json::object &params) {
        auto self = weak.lock();
        if (!self) {
            return;
        }

        const boost::json::value payload(params);
        std::optional<Params> event;
        try {
            event.emplace(boost::json::value_to<Params>(payload));
        } catch (...) {
            const auto failure = std::current_exception();
            try {
                auto base =
                    boost::json::value_to<types::network::BaseParameters>(
                        payload);
                self->dispatch_intercept(
                    MalformedEvent{std::move(base), failure}, phase,
                    &NetworkInterceptHandler::resolve_malformed_event);
            } catch (...) {
                logging::log_error("Could not decode intercepted network event",
                                   {}, failure);
            }
            return;
        }
        self->dispatch_intercept(*event, phase, resolve);
    };
}

void NetworkInterceptHandler::resolve_malformed_event(
    const MalformedEvent &event, const RequestKey &,
    const NetworkInterceptConfig &) {
    std::rethrow_exception(event.failure);
}

// ==================== Factory Method ====================

auto NetworkInterceptHandler::create(std::shared_ptr<Client> client,
                                     NetworkInterceptConfig config,
                                     const std::source_location &loc)
    -> Task<std::shared_ptr<NetworkInterceptHandler>> {

    using Result = Task<std::shared_ptr<NetworkInterceptHandler>>;
    auto executor = client->get_executor();
    return Result::defer(
        executor,
        [client = std::move(client), config = std::move(config),
         loc](Result result) mutable {
            boost::asio::co_spawn(
                result.get_executor(),
                initialize(std::move(client), std::move(config), result, loc),
                boost::asio::detached_t{});
        },
        loc);
}

auto NetworkInterceptHandler::initialize(
    std::shared_ptr<Client> client, NetworkInterceptConfig config,
    Task<std::shared_ptr<NetworkInterceptHandler>> result,
    std::source_location loc) -> boost::asio::awaitable<void> {
    const auto stop = result.get_stop_token();
    if (stop.stop_requested()) {
        result.fail(asyncx::EC{boost::asio::error::operation_aborted});
        co_return;
    }

    std::shared_ptr<NetworkInterceptHandler> handler;
    std::exception_ptr initialization_failure;
    try {
        std::ranges::sort(config.phases);
        const auto duplicates = std::ranges::unique(config.phases);
        config.phases.erase(duplicates.begin(), duplicates.end());
        if (config.contexts && !config.contexts->empty()) {
            co_await client->session()->await_context_topology(loc);
        }
        if (stop.stop_requested()) {
            result.fail(asyncx::EC{boost::asio::error::operation_aborted});
            co_return;
        }

        handler = std::shared_ptr<NetworkInterceptHandler>(
            new NetworkInterceptHandler(client, std::move(config)));

        const auto installed_config = handler->config_;
        for (const auto phase : installed_config->phases) {
            if (stop.stop_requested()) {
                break;
            }
            using enum types::network::InterceptPhase;
            std::string_view event_name;
            std::function<void(const boost::json::object &)> callback;
            switch (phase) {
            case BeforeRequestSent:
                event_name = bidi::ids::events::net_beforeRequestSent;
                callback = handler->make_event_callback(
                    phase, &NetworkInterceptHandler::resolve_before_request);
                break;
            case ResponseStarted:
                event_name = bidi::ids::events::net_responseStarted;
                callback = handler->make_event_callback(
                    phase, &NetworkInterceptHandler::resolve_response_started);
                break;
            case AuthRequired:
                event_name = bidi::ids::events::net_authRequired;
                callback = handler->make_event_callback(
                    phase, &NetworkInterceptHandler::resolve_auth_required);
                break;
            }
            auto subscription = co_await client->set_event_handler_subscription(
                event_name, std::move(callback), loc)();
            handler->subscriptions_.push_back(std::move(subscription));
        }
        if (!stop.stop_requested()) {
            handler->installing_ = true;
            auto id = co_await client->add_intercept(
                installed_config->phases, installed_config->contexts,
                installed_config->url_patterns, loc)();
            if (id.empty()) {
                throw std::runtime_error(
                    "Browser returned an empty intercept ID");
            }
            handler->intercept_id_ = std::move(id);
            handler->installing_ = false;

            auto events = std::exchange(handler->pending_install_events_, {});
            for (auto &event : events) {
                event(*handler, stop.stop_requested());
            }
            if (!stop.stop_requested()) {
                result.fulfill(std::move(handler));
                co_return;
            }
        }
    } catch (...) {
        initialization_failure = std::current_exception();
    }

    if (handler && handler->is_active()) {
        try {
            co_await handler->cleanup(loc)();
        } catch (...) {
            logging::log_error("Network intercept setup rollback failed", {},
                               std::current_exception());
        }
    }
    handler.reset();
    if (initialization_failure) {
        result.fail(initialization_failure);
    } else {
        result.fail(asyncx::EC{boost::asio::error::operation_aborted});
    }
}

auto NetworkInterceptHandler::cleanup(const std::source_location &loc)
    -> Task<void> {
    auto executor = client_->get_executor();
    return Task<void>::defer(
        executor,
        [self = shared_from_this(), loc](Task<void> result) {
            boost::asio::dispatch(result.get_executor(), [self, result, loc] {
                self->start_cleanup(result, loc);
            });
        },
        loc);
}

void NetworkInterceptHandler::start_cleanup(Task<void> result,
                                            std::source_location loc) {
    if (!cleanup_waiters_.empty()) {
        cleanup_waiters_.push_back(result);
        return;
    }
    if (!is_active()) {
        if (resolution_failure_) {
            result.fail(resolution_failure_);
        } else {
            result.fulfill();
        }
        return;
    }
    cleanup_waiters_.push_back(result);
    while (!resolutions_.empty()) {
        auto request = resolutions_.begin()->first;
        release_request(request);
    }
    // Requests arriving during cleanup are also released, but cannot delay
    // sending the removal command once this initial batch has completed.
    for (auto &[request, before_removal] : releasing_) {
        before_removal = true;
    }
    releases_before_removal_ = releasing_.size();
    pending_removal_ = loc;
    advance_cleanup();
}

void NetworkInterceptHandler::advance_cleanup() {
    if (pending_removal_ && releases_before_removal_ == 0) {
        const auto loc = *std::exchange(pending_removal_, {});
        remove_intercept(loc).finally([self = shared_from_this()](
                                          std::optional<asyncx::EC> ec,
                                          std::exception_ptr failure) {
            if (ec && !failure) {
                failure =
                    std::make_exception_ptr(boost::system::system_error(*ec));
            }
            if (!failure) {
                self->cleanup_succeeded_.store(true, std::memory_order_release);
                self->subscriptions_.clear();
            }
            self->cleanup_removal_ = failure;
            self->advance_cleanup();
        });
        return;
    }
    if (!cleanup_removal_ || !releasing_.empty()) {
        return;
    }
    auto failure = *cleanup_removal_ ? *cleanup_removal_ : resolution_failure_;
    cleanup_removal_.reset();
    auto waiters = std::exchange(cleanup_waiters_, {});
    for (const auto &waiter : waiters) {
        if (failure) {
            waiter.fail(failure);
        } else {
            waiter.fulfill();
        }
    }
}

NetworkInterceptHandler::~NetworkInterceptHandler() noexcept {
    if (!is_active()) {
        return;
    }
    try {
        while (!resolutions_.empty()) {
            auto request = resolutions_.begin()->first;
            release_request(request);
        }
        remove_intercept(std::source_location::current())
            .finally([id = intercept_id_](std::optional<asyncx::EC> ec,
                                          std::exception_ptr failure) {
                if (ec || failure) {
                    logging::log_error("Could not remove network intercept " +
                                           id,
                                       ec.value_or(asyncx::EC{}), failure);
                }
            });
    } catch (...) {
        logging::log_error("Could not schedule network intercept removal", {},
                           std::current_exception());
    }
}

void NetworkInterceptHandler::set_config(NetworkInterceptConfig new_config) {
    boost::asio::dispatch(
        client_->get_executor(),
        [self = shared_from_this(), config = std::move(new_config)]() mutable {
            config.phases = self->config_->phases;
            config.contexts = self->config_->contexts;
            config.url_patterns = self->config_->url_patterns;
            self->config_ = std::make_shared<const NetworkInterceptConfig>(
                std::move(config));
        });
}

auto NetworkInterceptHandler::matches_request(
    const types::network::BaseParameters &request,
    const NetworkInterceptConfig &config) const -> bool {
    return request.is_blocked && !request.request.empty() &&
           request.intercepts && !request.intercepts->empty() &&
           (!config.contexts || config.contexts->empty() ||
            (request.context && client_->session()->context_matches(
                                    *request.context, *config.contexts)));
}

auto NetworkInterceptHandler::track_request(
    const RequestKey &key, std::chrono::steady_clock::time_point deadline)
    -> std::optional<std::uint64_t> {
    if (resolutions_.contains(key) || releasing_.contains(key)) {
        return std::nullopt;
    }
    if (!cleanup_waiters_.empty() || client_->session()->shutdown_requested_) {
        release_request(key);
        return std::nullopt;
    }
    const auto generation = next_resolution_++;
    auto [it, inserted] = resolutions_.try_emplace(
        key,
        Resolution{boost::asio::steady_timer(client_->get_executor(), deadline),
                   {},
                   generation});
    assert(inserted);
    static_cast<void>(inserted);
    it->second.deadline.async_wait([weak = weak_from_this(), key,
                                    generation](boost::system::error_code ec) {
        if (auto self = weak.lock(); self && !ec) {
            const auto pending = self->resolutions_.find(key);
            if (pending == self->resolutions_.end() ||
                pending->second.attempt) {
                return;
            }
            self->finish_resolution(
                key,
                std::make_exception_ptr(
                    boost::system::system_error(boost::asio::error::timed_out)),
                generation);
        }
    });
    return generation;
}

template <class MakeTask>
void NetworkInterceptHandler::monitor_resolution(const RequestKey &request,
                                                 MakeTask make_task) {
    auto current = resolutions_.find(request);
    if (current == resolutions_.end()) {
        return;
    }
    auto task = make_task(current->second.deadline.expiry());
    current->second.attempt = task;
    // The command registry owns the same deadline once a decision is sent.
    boost::system::error_code ignored;
    current->second.deadline.cancel(ignored);
    task.finally([weak = weak_from_this(), request,
                  generation = current->second.generation](
                     std::optional<asyncx::EC> ec, std::exception_ptr failure) {
        if (auto self = weak.lock()) {
            if (ec && !failure) {
                failure =
                    std::make_exception_ptr(boost::system::system_error(*ec));
            }
            self->finish_resolution(request, failure, generation);
        }
    });
}

template <class Params>
void NetworkInterceptHandler::send_resolution(const RequestKey &request,
                                              std::string_view method,
                                              const Params &params,
                                              std::source_location loc) {
    monitor_resolution(request, [&](auto deadline) {
        return client_->network_resolution(
            method, boost::json::value_from(params).as_object(), loc, deadline);
    });
}

void NetworkInterceptHandler::finish_resolution(
    const RequestKey &request, std::exception_ptr failure,
    std::optional<std::uint64_t> generation) {
    auto it = resolutions_.find(request);
    if (it == resolutions_.end() ||
        (generation && it->second.generation != *generation)) {
        return;
    }
    if (!failure) {
        resolutions_.erase(it);
        return;
    }

    remember_failure(failure);
    release_request(request);
    logging::log_error("Could not resolve intercepted request " +
                           std::get<0>(request),
                       {}, failure);
}

void NetworkInterceptHandler::release_request(const RequestKey &request) {
    auto pending = resolutions_.extract(request);
    if (!pending.empty() && pending.mapped().attempt) {
        pending.mapped().attempt->request_stop();
    }
    if (!releasing_.try_emplace(request, false).second) {
        return;
    }

    const auto &[id, redirect, phase] = request;
    static_cast<void>(redirect);
    using namespace types::network;
    const auto loc = std::source_location::current();
    auto fallback =
        phase == InterceptPhase::AuthRequired
            ? client_->cleanup_command(
                  ids::methods::net_continueWithAuth,
                  boost::json::value_from(
                      ContinueWithAuthParameters{
                          id,
                          ContinueWithAuthNoCredentials{AuthAction::Cancel}})
                      .as_object(),
                  ErrorCode::NoSuchRequest, loc)
            : client_->cleanup_command(
                  ids::methods::net_failRequest,
                  boost::json::value_from(FailRequestParameters{id})
                      .as_object(),
                  ErrorCode::NoSuchRequest, loc);
    fallback.finally(
        [self = weak_from_this().lock(), request](std::optional<asyncx::EC> ec,
                                                  std::exception_ptr failure) {
            if (ec || failure) {
                logging::log_error("Could not release intercepted request " +
                                       std::get<0>(request),
                                   ec.value_or(asyncx::EC{}), failure);
                if (self) {
                    self->remember_failure(
                        failure ? failure
                                : std::make_exception_ptr(
                                      boost::system::system_error(*ec)));
                }
            }
            if (self) {
                const auto released = self->releasing_.extract(request);
                if (!released.empty() && released.mapped()) {
                    --self->releases_before_removal_;
                }
                self->advance_cleanup();
            }
        });
}

auto NetworkInterceptHandler::remove_intercept(const std::source_location &loc)
    -> Task<void> {
    return client_->cleanup_command(
        ids::methods::net_removeIntercept,
        boost::json::value_from(
            types::network::RemoveInterceptParameters{intercept_id_})
            .as_object(),
        ErrorCode::NoSuchIntercept, loc);
}

void NetworkInterceptHandler::remember_failure(std::exception_ptr failure) {
    if (!resolution_failure_) {
        resolution_failure_ = std::move(failure);
    }
}

namespace {

auto same_header(std::string_view first, std::string_view second) -> bool {
    return std::ranges::equal(
        first, second, [](unsigned char left, unsigned char right) {
            return std::tolower(left) == std::tolower(right);
        });
}

auto merged_headers(
    const std::vector<types::network::Header> &original,
    std::optional<std::vector<types::network::Header>> overrides)
    -> std::optional<std::vector<types::network::Header>> {
    if (!overrides) {
        return std::nullopt;
    }
    auto result = original;
    std::erase_if(result, [&](const auto &header) {
        return std::ranges::any_of(*overrides, [&](const auto &replacement) {
            return same_header(header.name, replacement.name);
        });
    });
    result.insert(result.end(), std::make_move_iterator(overrides->begin()),
                  std::make_move_iterator(overrides->end()));
    return result;
}

} // namespace

template <class Params>
void NetworkInterceptHandler::dispatch_intercept(
    const Params &params, types::network::InterceptPhase phase,
    InterceptResolver<Params> resolve) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    boost::asio::dispatch(
        client_->get_executor(),
        [self = shared_from_this(), params, phase, resolve, deadline] {
            self->process_intercept(params, phase, resolve, deadline, false);
        });
}

template <class Params>
void NetworkInterceptHandler::process_intercept(
    const Params &params, types::network::InterceptPhase phase,
    InterceptResolver<Params> resolve,
    std::chrono::steady_clock::time_point deadline, bool cancelled_install) {
    const auto config = config_;
    if (!matches_request(params.base, *config)) {
        return;
    }
    if (installing_) {
        pending_install_events_.emplace_back([params, phase, resolve, deadline](
                                                 NetworkInterceptHandler &self,
                                                 bool cancelled) {
            self.process_intercept(params, phase, resolve, deadline, cancelled);
        });
        return;
    }
    if (!is_active() || params.base.intercepts->front() != intercept_id_) {
        return;
    }
    const RequestKey key{params.base.request, params.base.redirect_count,
                         phase};
    if (cancelled_install) {
        release_request(key);
        return;
    }
    const auto generation = track_request(key, deadline);
    if (!generation) {
        return;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
        finish_resolution(key,
                          std::make_exception_ptr(boost::system::system_error(
                              boost::asio::error::timed_out)),
                          generation);
        return;
    }
    try {
        std::invoke(resolve, *this, params, key, *config);
    } catch (...) {
        auto failure = std::current_exception();
        // A policy can start cleanup before throwing.
        remember_failure(failure);
        finish_resolution(key, std::move(failure), generation);
    }
}

void NetworkInterceptHandler::handle_before_request(
    const types::network::BeforeRequestSentParameters &params) {
    dispatch_intercept(params,
                       types::network::InterceptPhase::BeforeRequestSent,
                       &NetworkInterceptHandler::resolve_before_request);
}

void NetworkInterceptHandler::handle_response_started(
    const types::network::ResponseStartedParameters &params) {
    dispatch_intercept(params, types::network::InterceptPhase::ResponseStarted,
                       &NetworkInterceptHandler::resolve_response_started);
}

void NetworkInterceptHandler::handle_auth_required(
    const types::network::AuthRequiredParameters &params) {
    dispatch_intercept(params, types::network::InterceptPhase::AuthRequired,
                       &NetworkInterceptHandler::resolve_auth_required);
}

void NetworkInterceptHandler::resolve_before_request(
    const types::network::BeforeRequestSentParameters &params,
    const RequestKey &key, const NetworkInterceptConfig &config) {
    RequestResolution resolution;
    auto custom = config.before_request_handler
                      ? (*config.before_request_handler)(params)
                      : std::nullopt;
    if (custom) {
        resolution = std::move(*custom);
    } else if (config.policy == NetworkInterceptPolicy::Custom) {
        return;
    } else if (config.policy == NetworkInterceptPolicy::FailAll) {
        resolution.action = InterceptAction::Fail;
    }

    using namespace types::network;
    const auto &id = params.base.request;
    switch (resolution.action) {
    case InterceptAction::Continue:
        send_resolution(
            key, ids::methods::net_continueRequest,
            ContinueRequestParameters{
                .request = id,
                .body = std::move(resolution.body),
                .cookies = std::move(resolution.cookies),
                .headers = merged_headers(params.request.headers,
                                          std::move(resolution.headers)),
                .method = std::move(resolution.method),
                .url = std::move(resolution.url)});
        break;
    case InterceptAction::Fail:
        send_resolution(key, ids::methods::net_failRequest,
                        FailRequestParameters{.request = id});
        break;
    case InterceptAction::Provide:
        if (resolution.cookies || resolution.method || resolution.url) {
            finish_resolution(key,
                              std::make_exception_ptr(std::invalid_argument(
                                  "Request rewrites cannot be applied to an "
                                  "injected response")));
            return;
        }
        send_resolution(
            key, ids::methods::net_provideResponse,
            ProvideResponseParameters{.request = id,
                                      .body = std::move(resolution.body),
                                      .cookies = {},
                                      .headers = std::move(resolution.headers),
                                      .reason_phrase = {},
                                      .status_code = 200});
        break;
    case InterceptAction::Ignore:
        break;
    }
}

void NetworkInterceptHandler::resolve_response_started(
    const types::network::ResponseStartedParameters &params,
    const RequestKey &key, const NetworkInterceptConfig &config) {
    ResponseResolution resolution;
    auto custom = config.response_started_handler
                      ? (*config.response_started_handler)(params)
                      : std::nullopt;
    if (custom) {
        resolution = std::move(*custom);
    } else if (config.policy == NetworkInterceptPolicy::Custom) {
        return;
    } else if (config.policy == NetworkInterceptPolicy::FailAll) {
        resolution.action = InterceptAction::Fail;
    }
    using namespace types::network;
    const auto &id = params.base.request;
    switch (resolution.action) {
    case InterceptAction::Continue:
        if (resolution.body) {
            finish_resolution(key,
                              std::make_exception_ptr(std::invalid_argument(
                                  "network.continueResponse cannot replace the "
                                  "response body")));
            return;
        }
        send_resolution(
            key, ids::methods::net_continueResponse,
            ContinueResponseParameters{
                .request = id,
                .cookies = std::move(resolution.cookies),
                .credentials = std::move(resolution.credentials),
                .headers = merged_headers(params.response.headers,
                                          std::move(resolution.headers)),
                .reason_phrase = std::move(resolution.reason_phrase),
                .status_code = resolution.status_code});
        break;
    case InterceptAction::Provide:
        if (resolution.credentials) {
            finish_resolution(
                key,
                std::make_exception_ptr(std::invalid_argument(
                    "network.provideResponse does not accept credentials")));
            return;
        }
        send_resolution(
            key, ids::methods::net_provideResponse,
            ProvideResponseParameters{.request = id,
                                      .body = std::move(resolution.body),
                                      .cookies = std::move(resolution.cookies),
                                      .headers = std::move(resolution.headers),
                                      .reason_phrase =
                                          std::move(resolution.reason_phrase),
                                      .status_code = resolution.status_code});
        break;
    case InterceptAction::Fail:
        send_resolution(key, ids::methods::net_failRequest,
                        FailRequestParameters{.request = id});
        break;
    case InterceptAction::Ignore:
        break;
    }
}

void NetworkInterceptHandler::resolve_auth_required(
    const types::network::AuthRequiredParameters &params, const RequestKey &key,
    const NetworkInterceptConfig &config) {
    using types::network::AuthAction;
    AuthResolution resolution;
    auto custom = config.auth_required_handler
                      ? (*config.auth_required_handler)(params)
                      : std::nullopt;
    if (custom) {
        resolution = std::move(*custom);
    } else if (config.policy == NetworkInterceptPolicy::Custom) {
        return;
    } else if (config.policy == NetworkInterceptPolicy::FailAll) {
        resolution.auth_action = AuthAction::Cancel;
    }
    if (resolution.action == InterceptAction::Ignore) {
        return;
    }
    if (resolution.action == InterceptAction::Provide) {
        finish_resolution(key, std::make_exception_ptr(std::invalid_argument(
                                   "HTTP response injection is unavailable for "
                                   "the authentication handler")));
        return;
    }
    if (resolution.action == InterceptAction::Fail) {
        resolution.auth_action = AuthAction::Cancel;
        resolution.credentials.reset();
    }
    monitor_resolution(key, [&](auto deadline) {
        return client_->network_auth_resolution(
            params.base.request, resolution.auth_action,
            std::move(resolution.credentials), std::source_location::current(),
            deadline);
    });
}

} // namespace bidi
}
