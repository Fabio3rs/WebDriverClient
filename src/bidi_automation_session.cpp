#include "bidi/automation_session.hpp"
#include "bidi/connection_builder.hpp"
#include "bidi/logging.hpp"
#include "bidi/script/marshalling.hpp"
#include "bidi/threading.hpp"
#include "bidi_methods.hpp"
#include <algorithm>
#include <boost/json/object.hpp>
#include <boost/json/string.hpp>
#include <limits>
#include <stdexcept>
#include <utility>

namespace bidi {

// ==================== Network Configuration Helpers ====================

namespace {

auto preload_arguments(const PreloadScriptConfig &preload)
    -> boost::json::array {
    boost::json::array arguments;
    if (!preload.arguments) {
        return arguments;
    }
    for (const auto &argument : *preload.arguments) {
        const auto *value =
            argument.value ? argument.value->if_object() : nullptr;
        const auto *channel = value ? value->if_contains("channel") : nullptr;
        if (argument.type != "channel" || !channel || !channel->is_string()) {
            throw std::invalid_argument(
                "Preload script arguments must be channel values");
        }
        arguments.emplace_back(
            boost::json::object{{"type", argument.type}, {"value", *value}});
    }
    return arguments;
}

auto configured_browsing_events(const BrowsingContextConfiguration &config)
    -> std::vector<std::string> {
    using namespace ids::events;
    std::vector<std::string> events;
    if (config.auto_subscribe_navigation_events) {
        for (auto event : {bc_navigationStarted, bc_domContentLoaded, bc_load,
                           bc_fragmentNavigated}) {
            events.emplace_back(event);
        }
    }
    if (config.auto_subscribe_user_prompts) {
        events.emplace_back(bc_userPromptOpened);
        events.emplace_back(bc_userPromptClosed);
    }
    return events;
}

constexpr std::string_view start_element_wait_function = R"js(
function(selector, selectorType, timeoutMs) {
    const findElement = () => {
        if (selectorType === "css") {
            return document.querySelector(selector);
        }
        return document.evaluate(
            selector, document, null, XPathResult.FIRST_ORDERED_NODE_TYPE, null
        ).singleNodeValue;
    };
    if (findElement() !== null) {
        return true;
    }

    let cancel;
    const promise = new Promise((resolve, reject) => {
        let observer = null;
        let timeoutId = null;
        const cleanup = () => {
            if (observer !== null) {
                observer.disconnect();
                observer = null;
            }
            if (timeoutId !== null) {
                clearTimeout(timeoutId);
                timeoutId = null;
            }
        };
        const finish = (found) => {
            cleanup();
            resolve(found);
        };
        cancel = () => finish(false);

        const check = () => {
            try {
                if (findElement() === null) {
                    return false;
                }
                finish(true);
            } catch (error) {
                cleanup();
                reject(error);
            }
            return true;
        };

        try {
            observer = new MutationObserver(check);
            observer.observe(document, {
                attributes: true,
                characterData: true,
                childList: true,
                subtree: true
            });
            timeoutId = setTimeout(() => {
                if (!check()) {
                    finish(false);
                }
            }, timeoutMs);
        } catch (error) {
            cleanup();
            reject(error);
        }
    });
    // The await command may arrive after an early rejection.
    promise.catch(() => {});
    return {promise, cancel};
}
)js";

[[nodiscard]] constexpr auto selector_type_name(ElementSelectorType type)
    -> std::string_view {
    switch (type) {
    case ElementSelectorType::css:
        return "css";
    case ElementSelectorType::xpath:
        return "xpath";
    }
    std::unreachable();
}

/**
 * @brief Apply extra headers to request resolution
 *
 * Merges extra_headers into the resolution's headers field.
 * Creates headers field if it doesn't exist.
 */
void apply_extra_headers(
    RequestResolution &resolution,
    const std::map<std::string, std::string> &extra_headers) {
    if (extra_headers.empty()) {
        return;
    }

    // Convert map to Header vector
    std::vector<types::network::Header> headers;
    headers.reserve(extra_headers.size());

    for (const auto &[name, value] : extra_headers) {
        headers.push_back(types::network::Header{
            .name = name,
            .value = types::network::StringBytes{.value = value}});
    }

    // Merge with existing headers (if any)
    if (resolution.headers) {
        resolution.headers->insert(resolution.headers->end(),
                                   std::make_move_iterator(headers.begin()),
                                   std::make_move_iterator(headers.end()));
    } else {
        resolution.headers = std::move(headers);
    }
}

[[nodiscard]] auto
wrap_before_request_callback(const NetworkConfiguration &config)
    -> std::optional<BeforeRequestCallback> {
    if (config.intercept_policy != NetworkInterceptPolicy::Custom &&
        config.extra_headers.empty()) {
        return std::nullopt;
    }
    auto handler = config.intercept_policy == NetworkInterceptPolicy::Custom
                       ? config.before_request_handler
                       : std::nullopt;
    if (!handler && config.extra_headers.empty()) {
        return std::nullopt;
    }
    return [handler = std::move(handler), headers = config.extra_headers,
            policy = config.intercept_policy](
               const types::network::BeforeRequestSentParameters &params)
               -> std::optional<RequestResolution> {
        RequestResolution resolution;
        if (handler) {
            auto selected = (*handler)(params);
            if (!selected) {
                return std::nullopt;
            }
            resolution = std::move(*selected);
        } else if (policy == NetworkInterceptPolicy::FailAll) {
            resolution.action = InterceptAction::Fail;
        }

        if (resolution.action == InterceptAction::Continue) {
            apply_extra_headers(resolution, headers);
        }
        return resolution;
    };
}

/**
 * @brief Wrap authRequired callback with default authentication
 *
 * A configured callback supplies the decision under the Custom policy.
 */
[[nodiscard]] auto
wrap_auth_required_callback(const NetworkConfiguration &net_config)
    -> std::optional<AuthRequiredCallback> {
    auto handler = net_config.intercept_policy == NetworkInterceptPolicy::Custom
                       ? net_config.auth_required_handler
                       : std::nullopt;
    if (!net_config.default_auth && !handler) {
        return std::nullopt;
    }

    return
        [handler = std::move(handler), credentials = net_config.default_auth](
            const types::network::AuthRequiredParameters &params)
            -> std::optional<AuthResolution> {
            if (handler) {
                return (*handler)(params);
            }

            return AuthResolution{
                .action = InterceptAction::Continue,
                .auth_action = types::network::AuthAction::ProvideCredentials,
                .credentials = credentials};
        };
}

void check_cleanup_response(const core::ParsedResponse &response,
                            std::string_view missing = {}) {
    if (!response.is_success &&
        (missing.empty() || response.error_code_raw != missing)) {
        throw std::runtime_error(response.method +
                                 " failed: " + response.error_code_raw + " - " +
                                 response.error_message);
    }
}

} // anonymous namespace

// ==================== Public Helper Functions ====================

/**
 * @brief Build NetworkInterceptConfig from NetworkConfiguration
 *
 * Converts AutomationSession's network configuration to NetworkInterceptHandler
 * configuration, applying convenience features and validation.
 *
 * @param net_config Source configuration from AutomationSessionConfig
 * @param context_id Browsing context ID to filter intercepts
 * @return Expected NetworkInterceptConfig or error string
 */
[[nodiscard]] auto
build_network_intercept_config(const NetworkConfiguration &net_config,
                               std::string_view context_id)
    -> std::expected<NetworkInterceptConfig, std::string> {

    // Validation (fail fast with clear error messages)
    if (!net_config.extra_headers.empty() &&
        !net_config.enable_network_intercept) {
        return std::unexpected(
            "extra_headers requires enable_network_intercept = true");
    }

    if (net_config.default_auth && !net_config.enable_network_intercept) {
        return std::unexpected(
            "default_auth requires enable_network_intercept = true");
    }

    using types::network::InterceptPhase;
    auto phases = net_config.intercept_phases;
    auto include_phase = [&](InterceptPhase phase) {
        if (std::ranges::find(phases, phase) == phases.end()) {
            phases.push_back(phase);
        }
    };
    if (!net_config.extra_headers.empty()) {
        include_phase(InterceptPhase::BeforeRequestSent);
    }
    if (net_config.default_auth) {
        include_phase(InterceptPhase::AuthRequired);
    }

    NetworkInterceptConfig intercept_config{
        .policy = net_config.intercept_policy,
        .phases = std::move(phases),
        .contexts = std::vector<std::string>{std::string(context_id)},
        .url_patterns = net_config.intercept_patterns.empty()
                            ? std::nullopt
                            : std::make_optional(net_config.intercept_patterns),
        .before_request_handler = wrap_before_request_callback(net_config),
        .response_started_handler =
            net_config.intercept_policy == NetworkInterceptPolicy::Custom
                ? net_config.response_started_handler
                : std::nullopt,
        .auth_required_handler = wrap_auth_required_callback(net_config)};

    return intercept_config;
}

// ==================== AutomationSession Implementation ====================

// Phase 1 constructor: HTTP-only initialization (before WebSocket connect)
AutomationSession::AutomationSession(
    std::unique_ptr<IoContextRunner> runner, std::string websocket_url,
    std::shared_ptr<SessionGuard> session_guard, AutomationSessionConfig config)
    : runner_(std::move(runner)), client_guard_(nullptr), context_id_{},
      websocket_url_(std::move(websocket_url)),
      session_guard_(std::move(session_guard)), config_(std::move(config)) {}

auto AutomationSession::initialize_client() -> boost::asio::awaitable<void> {
    if (client_guard_) {
        co_return;
    }
    if (websocket_url_.empty()) {
        throw std::logic_error("AutomationSession has no WebSocket endpoint");
    }

    auto client = co_await Client::connect(runner_->get(), websocket_url_)();
    if (!client) {
        throw std::runtime_error(
            "Failed to establish BiDi WebSocket connection");
    }
    client_guard_ = std::make_unique<ClientGuard>(client);
    client->default_script_ownership_ = config_.script.default_ownership;
    if (config_.retry_policy) {
        client->retry_policy_ =
            std::make_shared<resilience::RetryPolicy>(*config_.retry_policy);
    }
    client->default_serialization_ = config_.script.default_serialization;
    client->default_screenshot_format_ =
        config_.browsing_context.default_screenshot_format;

    if (auto events = configured_browsing_events(config_.browsing_context);
        !events.empty()) {
        configured_events_ = co_await client->subscribe(events)();
    }
    preload_script_ids_.reserve(config_.script.preload_scripts.size());
    for (const auto &preload : config_.script.preload_scripts) {
        auto id = co_await client->add_preload_script(
            preload.function_declaration, preload_arguments(preload),
            preload.sandbox ? std::string_view(*preload.sandbox)
                            : std::string_view{})();
        preload_script_ids_.push_back(std::move(id));
    }
    context_id_ = co_await client->create_context()();
    if (context_id_.empty()) {
        throw std::runtime_error(
            "Browser returned an empty browsing context ID");
    }

    if (const auto &viewport = config_.browsing_context.default_viewport) {
        boost::json::object dimensions{{"width", viewport->width},
                                       {"height", viewport->height}};
        boost::json::object params{{"context", context_id_},
                                   {"viewport", std::move(dimensions)}};
        auto response = co_await client->session()->send_command_awaitable(
            "browsingContext.setViewport", std::move(params));
        if (!response.is_success) {
            throw std::runtime_error("browsingContext.setViewport failed: " +
                                     response.error_message);
        }
    }

    if (config_.network.cache_behavior ==
        NetworkConfiguration::CacheBehavior::bypass) {
        co_await set_cache_behavior(true, core::BiDiSession::kDefaultTimeout);
    }

    if (config_.network.enable_network_intercept) {
        auto config =
            build_network_intercept_config(config_.network, context_id_);
        if (!config) {
            throw std::runtime_error("Network configuration error: " +
                                     config.error());
        }
        network_handler_ =
            co_await NetworkInterceptHandler::create(client, *config)();
    }
}

auto AutomationSession::set_cache_behavior(bool bypass,
                                           std::chrono::milliseconds timeout)
    -> boost::asio::awaitable<void> {
    auto session = client_guard_->client()->session();
    boost::json::object params{{"cacheBehavior", bypass ? "bypass" : "default"},
                               {"contexts", boost::json::array{context_id_}}};
    const auto method = ids::methods::net_setCacheBehavior;
    auto request =
        bypass
            ? session->send_command_awaitable(method, std::move(params),
                                              timeout)
            : session->send_cleanup_command(method, std::move(params), timeout);
    check_cleanup_response(co_await std::move(request),
                           bypass ? std::string_view{} : "no such frame");
}

auto AutomationSession::shutdown_client() -> boost::asio::awaitable<void> {
    if (!client_guard_) {
        co_return;
    }

    auto client = client_guard_->client();
    auto session = client->session();
    co_await boost::asio::co_spawn(session->get_executor(),
                                   core::BiDiSession::quiesce(session),
                                   boost::asio::use_awaitable);
    std::exception_ptr cleanup_error;
    if (network_handler_) {
        try {
            co_await network_handler_->cleanup()();
        } catch (...) {
            cleanup_error = std::current_exception();
        }
        network_handler_.reset();
    }

    const auto preload_deadline =
        std::chrono::steady_clock::now() + config_.pending_operations_timeout;
    for (const auto &id : preload_script_ids_) {
        try {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    preload_deadline - std::chrono::steady_clock::now());
            auto params = commands::script::remove_preload_script(id);
            const auto response = co_await session->send_cleanup_command(
                ids::methods::script_removePreloadScript, std::move(params),
                std::max(remaining, std::chrono::milliseconds::zero()));
            check_cleanup_response(response, "no such script");
        } catch (...) {
            if (!cleanup_error) {
                cleanup_error = std::current_exception();
            }
        }
    }
    preload_script_ids_.clear();
    if (!context_id_.empty() &&
        config_.network.cache_behavior ==
            NetworkConfiguration::CacheBehavior::bypass) {
        try {
            co_await set_cache_behavior(false,
                                        config_.pending_operations_timeout);
        } catch (...) {
            if (!cleanup_error) {
                cleanup_error = std::current_exception();
            }
        }
    }
    try {
        co_await session->await_pending_operations_complete(
            config_.pending_operations_timeout);
    } catch (...) {
        if (!cleanup_error) {
            cleanup_error = std::current_exception();
        }
    }
    if (!context_id_.empty()) {
        try {
            auto params = commands::browsing_context::close(context_id_);
            const auto response = co_await session->send_cleanup_command(
                ids::methods::bc_close, std::move(params),
                config_.pending_operations_timeout);
            check_cleanup_response(response, "no such frame");
        } catch (...) {
            if (!cleanup_error) {
                cleanup_error = std::current_exception();
            }
        }
    }
    client_guard_->clear_subscriptions();
    configured_events_ = {};
    try {
        co_await session->async_disconnect(boost::asio::use_awaitable);
    } catch (...) {
        if (!cleanup_error) {
            cleanup_error = std::current_exception();
        }
    }
    release_client();
    context_id_.clear();

    if (cleanup_error) {
        std::rethrow_exception(cleanup_error);
    }
}

void AutomationSession::cleanup() noexcept {
    if (!running_) {
        return;
    }
    if (running_->test_and_set(std::memory_order_acquire)) {
        logging::log_error(
            "AutomationSession cleanup requires an idle workflow");
        return;
    }
    if (!runner_) {
        running_->clear(std::memory_order_release);
        return;
    }
    if (runner_->get_executor().running_in_this_thread()) {
        running_->clear(std::memory_order_release);
        logging::log_error(
            "AutomationSession cleanup requires a caller outside its executor");
        return;
    }

    shutdown_client_blocking();
    release_resources();
    running_->clear(std::memory_order_release);
}

void AutomationSession::shutdown_client_blocking() noexcept {
    try {
        if (client_guard_ && runner_->get().stopped()) {
            throw std::logic_error(
                "AutomationSession executor stopped before cleanup");
        }
        if (client_guard_) {
            boost::asio::co_spawn(runner_->get(), shutdown_client(),
                                  boost::asio::use_future)
                .get();
        }
    } catch (...) {
        logging::log_error("AutomationSession shutdown failed", {},
                           std::current_exception());
    }
}

void AutomationSession::release_client() noexcept {
    if (!client_guard_) {
        return;
    }
    if (auto &client = client_guard_->client()) {
        client->session()->retained_io_context_ = runner_->owned_;
        client.reset();
    }
    client_guard_.reset();
}

void AutomationSession::release_resources() noexcept {
    network_handler_.reset();
    configured_events_ = {};
    preload_script_ids_.clear();
    if (runner_->owned_) {
        release_client();
    } else {
        client_guard_.reset();
    }
    runner_.reset();
    session_guard_.reset();
}

AutomationSession::~AutomationSession() noexcept {
    if (runner_ && runner_->get_executor().running_in_this_thread()) {
        auto work = boost::asio::make_work_guard(runner_->get());
        boost::asio::post(
            core::ThreadingContext::shutdown_executor(),
            [owner = std::move(*this), work = std::move(work)]() mutable {
                owner.shutdown_client_blocking();
                work.reset();
                owner.release_resources();
            });
        return;
    }
    cleanup();
}

auto AutomationSession::operator=(AutomationSession &&other)
    -> AutomationSession & {
    if (this != &other) {
        AutomationSession previous(std::move(*this));
        running_ = std::move(other.running_);
        runner_ = std::move(other.runner_);
        client_guard_ = std::move(other.client_guard_);
        context_id_ = std::move(other.context_id_);
        websocket_url_ = std::move(other.websocket_url_);
        session_guard_ = std::move(other.session_guard_);
        config_ = std::move(other.config_);
        preload_script_ids_ = std::move(other.preload_script_ids_);
        configured_events_ = std::move(other.configured_events_);
        network_handler_ = std::move(other.network_handler_);
    }
    return *this;
}

// Static factory (blocking HTTP handshake only, WebSocket deferred to run())
// Backward-compatible version - delegates to config-based start()
auto AutomationSession::start(std::string_view webdriver_url, bool headless)
    -> AutomationSession {
    // Create default config from parameters
    AutomationSessionConfig config{};
    config.webdriver_url = std::string(webdriver_url);
    config.headless = headless;

    // Delegate to config-based start()
    return start(config);
}

// Config-based static factory (blocking HTTP handshake only, WebSocket deferred
// to run())
auto AutomationSession::start(const AutomationSessionConfig &config)
    -> AutomationSession {

    if (config.pending_operations_timeout < std::chrono::milliseconds::zero()) {
        throw std::invalid_argument(
            "Pending operations timeout must be non-negative");
    }
    if (config.retry_policy &&
        (config.retry_policy->max_attempts < 1 ||
         config.retry_policy->base_delay < std::chrono::milliseconds::zero())) {
        throw std::invalid_argument(
            "Retry requires a positive attempt limit and a non-negative delay");
    }
    if (auto network = build_network_intercept_config(config.network, {});
        !network) {
        throw std::invalid_argument(network.error());
    }
    if (const auto &viewport = config.browsing_context.default_viewport;
        viewport && (viewport->width <= 0 || viewport->height <= 0)) {
        throw std::invalid_argument("Viewport dimensions must be positive");
    }
    auto runner = config.external_io_context
                      ? std::make_unique<IoContextRunner>(
                            config.external_io_context->get())
                      : std::make_unique<IoContextRunner>();

    // Phase 2: HTTP handshake only (blocking, synchronous, NO WebSocket yet)
    auto builder = connect_to(config.webdriver_url);

    builder = builder.with_args(config.browser_args);
    if (config.headless) {
        builder = builder.headless();
    }

    // Get WebSocket URL via HTTP handshake (blocking)
    auto [ws_url, session_guard] = std::move(builder).get_websocket_url();

    bidi::logging::log_info("AutomationSession HTTP handshake complete: ws=" +
                            ws_url);

    // Return with deferred WebSocket connection
    // Phase 2 (WebSocket connect + context creation + config application) will
    // happen in run()
    return {std::move(runner), std::move(ws_url), std::move(session_guard),
            config};
}

// Navigate (async, returns lazy Task)
auto AutomationSession::navigate(std::string_view url,
                                 const std::source_location &loc)
    -> Task<std::string> {
    return navigate(url, config_.default_navigation_wait, loc);
}

auto AutomationSession::navigate(
    std::string_view url, commands::browsing_context::ReadinessState wait,
    const std::source_location &loc) -> Task<std::string> {
    if (!client_guard_) {
        throw std::runtime_error(
            "Navigate called before run() - WebSocket not connected");
    }
    return client_guard_->client()->navigate(context_id_, url, wait, loc);
}

// Evaluate (async, returns lazy Task)
auto AutomationSession::evaluate(std::string_view expression,
                                 const std::source_location &loc)
    -> Task<boost::json::object> {
    if (!client_guard_) {
        throw std::runtime_error(
            "Evaluate called before run() - WebSocket not connected");
    }
    return client_guard_->client()->evaluate(expression, context_id_, true,
                                             loc);
}

// Get page title (convenience wrapper)
auto AutomationSession::get_title(const std::source_location &loc)
    -> Task<std::string> {
    return evaluate_as_or("document.title", std::string(""), loc);
}

// Get current URL (convenience wrapper)
auto AutomationSession::get_url(const std::source_location &loc)
    -> Task<std::string> {
    return evaluate_as_or("document.location.href", std::string(""), loc);
}

auto AutomationSession::wait_for_element(std::string_view selector,
                                         std::chrono::milliseconds timeout,
                                         ElementSelectorType type,
                                         const std::source_location &loc)
    -> Task<bool> {
    if (!client_guard_) {
        throw std::runtime_error(
            "wait_for_element called before run() - WebSocket not connected");
    }
    if (timeout.count() < 0 ||
        timeout.count() > std::numeric_limits<std::int32_t>::max()) {
        throw std::invalid_argument(
            "wait_for_element timeout must be between 0ms and 2147483647ms");
    }

    auto arguments = script::make_args_array(selector, selector_type_name(type),
                                             timeout.count());
    auto client = client_guard_->client();
    auto executor = client->get_executor();
    return Task<bool>::defer(
        executor,
        [client = std::move(client), context = context_id_,
         arguments = std::move(arguments), timeout,
         loc](Task<bool> result) mutable {
            boost::asio::dispatch(
                result.get_executor(),
                [client = std::move(client), context = std::move(context),
                 arguments = std::move(arguments), timeout, result,
                 loc]() mutable {
                    auto session = client->session();
                    if (session->shutdown_requested_ ||
                        session->disconnecting_ ||
                        result.get_stop_token().stop_requested()) {
                        result.fail(
                            asyncx::EC{boost::asio::error::operation_aborted});
                        return;
                    }
                    ++session->active_composed_operations_;
                    try {
                        boost::asio::co_spawn(
                            result.get_executor(),
                            run_element_wait(
                                std::move(client), std::move(context),
                                std::move(arguments), timeout, result, loc),
                            [session, result](std::exception_ptr failure) {
                                if (failure) {
                                    result.fail(failure);
                                }
                                session->complete_composed_operation();
                            });
                    } catch (...) {
                        result.fail(std::current_exception());
                        session->complete_composed_operation();
                    }
                });
        },
        loc);
}

auto AutomationSession::run_element_wait(std::shared_ptr<Client> client,
                                         std::string context,
                                         boost::json::array arguments,
                                         std::chrono::milliseconds timeout,
                                         Task<bool> result,
                                         std::source_location loc)
    -> boost::asio::awaitable<void> {
    using commands::script::ResultOwnership;
    constexpr auto script_policy =
        script::script_eval_policy::throw_on_script_exception;
    auto session = client->session();
    const auto stop = result.get_stop_token();
    std::optional<bool> found;
    std::optional<asyncx::EC> error;
    std::exception_ptr failure;
    std::string handle;
    std::string realm;
    try {
        if (!stop.stop_requested()) {
            auto start = commands::script::call_function(
                start_element_wait_function,
                {.context = context, .sandbox = {}}, std::move(arguments),
                false, ResultOwnership::root);
            // Preserve the acquisition reply during shutdown so we can release
            // its handle.
            const auto started = co_await session->send_cleanup_command(
                ids::methods::script_callFunction, std::move(start),
                core::BiDiSession::kDefaultTimeout, loc);
            if (started.timeout_expired) {
                throw boost::system::system_error(
                    boost::asio::error::timed_out);
            }
            check_cleanup_response(started);
            if (script::is_script_exception_result(started.result)) {
                throw script::ScriptEvaluateException(
                    script::parse_script_exception(started.result));
            }
            const auto &remote = started.result.at("result").as_object();
            if (remote.at("type") == "boolean") {
                found = remote.at("value").as_bool();
            } else {
                realm = boost::json::value_to<std::string>(
                    started.result.at("realm"));
                handle =
                    boost::json::value_to<std::string>(remote.at("handle"));
                if (session->shutdown_requested_ || session->disconnecting_) {
                    error = boost::asio::error::operation_aborted;
                } else if (!stop.stop_requested()) {
                    auto params = commands::script::call_function(
                        "wait => wait.promise",
                        {.context = context, .sandbox = {}},
                        boost::json::array{
                            boost::json::object{{"handle", handle}}},
                        true, ResultOwnership::none);
                    params["target"] = boost::json::object{{"realm", realm}};
                    auto wait = client->call_function_command(
                        std::move(params), script_policy,
                        timeout + core::BiDiSession::kDefaultTimeout, loc);
                    asyncx::detail::StopCallback cancellation(
                        stop,
                        [weak = wait.weak()] { weak.try_request_stop(); });
                    found = script::extract_value_from_outcome<bool>(
                        co_await wait());
                }
            }
        }
    } catch (const boost::system::system_error &transport_error) {
        error = transport_error.code();
    } catch (...) {
        failure = std::current_exception();
    }

    if (!handle.empty()) {
        try {
            co_await release_element_wait(session, std::move(realm),
                                          std::move(handle), !found.has_value(),
                                          loc);
        } catch (...) {
            auto cleanup_failure = std::current_exception();
            if (found) {
                result.fail(cleanup_failure);
                co_return;
            }
            bidi::logging::log_error("Could not release browser element wait",
                                     {}, cleanup_failure);
        }
    }
    if (found) {
        result.fulfill(*found);
    } else if (stop.stop_requested()) {
        result.fail(asyncx::EC{boost::asio::error::operation_aborted});
    } else if (error) {
        result.fail(*error);
    } else {
        result.fail(failure);
    }
}

auto AutomationSession::release_element_wait(
    std::shared_ptr<core::BiDiSession> session, std::string realm,
    std::string handle, bool cancel, std::source_location loc)
    -> boost::asio::awaitable<void> {
    constexpr auto cleanup_timeout = std::chrono::seconds(2);
    std::exception_ptr cancellation_failure;
    if (cancel) {
        auto params = commands::script::call_function(
            "wait => wait.cancel()", {.context = {}, .sandbox = {}},
            boost::json::array{boost::json::object{{"handle", handle}}}, false,
            commands::script::ResultOwnership::none);
        params["target"] = boost::json::object{{"realm", realm}};
        try {
            check_cleanup_response(co_await session->send_cleanup_command(
                                       ids::methods::script_callFunction,
                                       std::move(params), cleanup_timeout, loc),
                                   "no such frame");
        } catch (...) {
            cancellation_failure = std::current_exception();
        }
    }

    boost::json::object disown{
        {"target", boost::json::object{{"realm", std::move(realm)}}},
        {"handles", boost::json::array{std::move(handle)}}};
    check_cleanup_response(co_await session->send_cleanup_command(
                               ids::methods::script_disown, std::move(disown),
                               cleanup_timeout, loc),
                           "no such frame");
    if (cancellation_failure) {
        std::rethrow_exception(cancellation_failure);
    }
}

} // namespace bidi
