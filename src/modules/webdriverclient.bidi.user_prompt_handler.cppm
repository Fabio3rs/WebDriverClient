/**
 * @file webdriverclient.bidi.user_prompt_handler.cppm
 * @brief Policy-based user prompt handling for WebDriver BiDi
 *
 * Provides three levels of abstraction for browser user prompt handling:
 * 1. Policy system (this file): Zero-cost policy-based dispatch
 * 2. RAII guard: Automatic subscription management
 * 3. Convenience APIs: Strongly-typed event callbacks
 *
 * Architectural rationale:
 * - Zero-cost abstractions: Policy dispatch via switch (no virtual calls)
 * - C.45 compliance: Factory methods for construction
 * - F.51 compliance: Default arguments over overloading
 * - ES.20 compliance: All members explicitly initialized
 * - Type safety: Strongly-typed UserPromptResolution instead of raw JSON
 *
 * @see USER_PROMPT_HANDLER_ARCHITECTURE.md
 */

export module webdriverclient.bidi.user_prompt_handler;

import std;
export import webdriverclient.bidi.client;
import webdriverclient.bidi.ids;
import webdriverclient.logging;
export import webdriverclient.bidi.types.browsing_context;

export namespace bidi {

/**
 * @brief User prompt handling policy
 *
 * Zero-cost dispatch mechanism for common prompt handling patterns.
 * Switch-based dispatch avoids virtual call overhead.
 *
 * @see F.51 - Prefer default arguments over overloading
 * @see ES.20 - Always initialize objects
 */
enum class UserPromptPolicy : std::uint8_t {
    AcceptAll,  ///< Accept all prompts (alerts, confirms), provide empty text
                ///< for prompts
    DismissAll, ///< Dismiss all prompts
    IgnoreAll,  ///< Don't handle automatically (manual handling required)
    Custom      ///< Use callback for custom logic
};

/**
 * @brief User prompt handler callback signature
 *
 * Takes opened parameters, returns action to perform.
 * Return std::nullopt to skip handling (leave prompt open).
 *
 * @param params Strongly-typed prompt opened event parameters
 * @return Resolution to apply, or std::nullopt to skip handling
 *
 * Example:
 * @code
 * UserPromptCallback callback = [](const auto& params) {
 *     using enum bidi::types::browsing_context::UserPromptType;
 *     switch (params.type) {
 *         case Alert:
 *             return UserPromptResolution{};  // Accept
 *         case Confirm:
 *             return UserPromptResolution{.accept = false};  // Dismiss
 *         case Prompt:
 *             return UserPromptResolution{.accept = true, .user_text =
 * "input"}; default: return std::nullopt;  // Skip
 *     }
 * };
 * @endcode
 */
using UserPromptCallback =
    std::function<std::optional<types::browsing_context::UserPromptResolution>(
        const types::browsing_context::UserPromptOpenedParameters &)>;

/**
 * @brief User prompt handler configuration
 *
 * Combines policy with optional custom callback.
 * Factory methods provide ergonomic construction following C.45.
 *
 * @see C.45 - Prefer factory functions for construction
 * @see ES.20 - Always initialize objects
 *
 * Example:
 * @code
 * // Accept all prompts automatically
 * auto config = UserPromptHandlerConfig::accept_all();
 *
 * // Custom logic per prompt type
 * auto config = UserPromptHandlerConfig::custom(
 *     [](const auto& params) { return some_resolution; });
 * @endcode
 */
struct UserPromptHandlerConfig {
    UserPromptPolicy policy{UserPromptPolicy::AcceptAll};
    std::optional<UserPromptCallback>
        custom_handler; ///< Only for Custom policy

    // Factory methods (C.45 - prefer factory functions for construction)

    /**
     * @brief Create config that accepts all prompts automatically
     * @return Config with AcceptAll policy
     */
    [[nodiscard]] static auto accept_all() -> UserPromptHandlerConfig {
        return UserPromptHandlerConfig{.policy = UserPromptPolicy::AcceptAll,
                                       .custom_handler = std::nullopt};
    }

    /**
     * @brief Create config that dismisses all prompts automatically
     * @return Config with DismissAll policy
     */
    [[nodiscard]] static auto dismiss_all() -> UserPromptHandlerConfig {
        return UserPromptHandlerConfig{.policy = UserPromptPolicy::DismissAll,
                                       .custom_handler = std::nullopt};
    }

    /**
     * @brief Create config that ignores all prompts (manual handling required)
     * @return Config with IgnoreAll policy
     */
    [[nodiscard]] static auto ignore_all() -> UserPromptHandlerConfig {
        return UserPromptHandlerConfig{.policy = UserPromptPolicy::IgnoreAll,
                                       .custom_handler = std::nullopt};
    }

    /**
     * @brief Create config with custom callback logic
     * @param callback Function to invoke for each prompt
     * @return Config with Custom policy and provided callback
     */
    [[nodiscard]] static auto custom(UserPromptCallback callback)
        -> UserPromptHandlerConfig {
        return UserPromptHandlerConfig{.policy = UserPromptPolicy::Custom,
                                       .custom_handler = std::move(callback)};
    }
};

// ======================== JSON Conversion Helpers ========================

/**
 * @brief Convert JSON object to UserPromptOpenedParameters
 *
 * Extracts fields from browsingContext.userPromptOpened event params.
 * Defensive parsing: validates all required fields, gracefully handles optional
 * fields.
 *
 * @param obj JSON object from BiDi event
 * @return Strongly-typed parameters struct
 * @throws std::runtime_error if required fields are missing or invalid
 */
[[nodiscard]] auto from_json_prompt_opened(const boost::json::object &obj)
    -> types::browsing_context::UserPromptOpenedParameters;

/**
 * @brief Convert JSON object to UserPromptClosedParameters
 *
 * Extracts fields from browsingContext.userPromptClosed event params.
 * Defensive parsing: validates all required fields, gracefully handles optional
 * fields.
 *
 * @param obj JSON object from BiDi event
 * @return Strongly-typed parameters struct
 * @throws std::runtime_error if required fields are missing or invalid
 */
[[nodiscard]] auto from_json_prompt_closed(const boost::json::object &obj)
    -> types::browsing_context::UserPromptClosedParameters;

// ======================== RAII UserPromptHandler ========================

/**
 * @brief RAII guard for automatic user prompt handling
 *
 * Subscribes to browsingContext.userPromptOpened event and applies policy-based
 * handling. Automatically unsubscribes on destruction (RAII).
 *
 * Architectural guarantees:
 * - C.21: Move-only semantics (subscription is move-only resource)
 * - C.31: Destructor never throws (RAII cleanup)
 * - C.45: Factory method for construction (private constructor)
 * - F.15: Return values over out-parameters (Task<UserPromptHandler>)
 * - ES.20: All members explicitly initialized
 *
 * Zero-cost abstractions:
 * - Policy dispatch via switch statement (no virtual dispatch)
 * - Uses existing Client::Subscription (no additional allocations)
 * - Fire-and-forget prompt handling via .finally() terminal
 *
 * Example usage:
 * @code
 * auto client = co_await bidi::Client::connect(io, url);
 * auto prompt_handler = co_await bidi::UserPromptHandler::create(
 *     client, bidi::UserPromptHandlerConfig::accept_all());
 * // All prompts automatically handled until prompt_handler destroyed
 * co_await client->navigate(ctx, "http://example.com/alerts");
 * // RAII: prompt_handler auto-unsubscribes when out of scope
 * @endcode
 *
 * @see USER_PROMPT_HANDLER_ARCHITECTURE.md
 * @see C.21 - Prefer RAII and move semantics for resources
 * @see C.31 - Destructors must not throw
 * @see C.45 - Prefer factory functions for non-trivial initialization
 */
class UserPromptHandler {
  public:
    /**
     * @brief Factory method to create UserPromptHandler with async
     * subscription
     *
     * Subscribes to browsingContext.userPromptOpened event and returns RAII
     * guard.
     *
     * @param client Shared pointer to Client (must outlive handler)
     * @param config Policy configuration (default: accept_all)
     * @return Task<std::shared_ptr<UserPromptHandler>> - Lazy, awaitable
     *
     * @see F.15 - Return values over out-parameters
     * @see C.45 - Prefer factory functions for construction
     *
     * Usage:
     * @code
     * auto handler = co_await UserPromptHandler::create(client);
     * // or with custom config:
     * auto handler = co_await UserPromptHandler::create(
     *     client, UserPromptHandlerConfig::dismiss_all());
     * @endcode
     */
    [[nodiscard]] static auto create(
        std::shared_ptr<Client> client,
        UserPromptHandlerConfig config = UserPromptHandlerConfig::accept_all())
        -> Task<std::shared_ptr<UserPromptHandler>>;

    /**
     * @brief Destructor automatically unsubscribes (RAII)
     *
     * @see C.31 - Destructors must not throw
     */
    ~UserPromptHandler() noexcept = default;

    /**
     * @brief Move constructor (C.21 - move-only semantics)
     */
    UserPromptHandler(UserPromptHandler &&) noexcept = default;

    /**
     * @brief Move assignment operator (C.21 - move-only semantics)
     */
    auto operator=(UserPromptHandler &&) noexcept
        -> UserPromptHandler & = default;

    /**
     * @brief Deleted copy constructor (move-only resource)
     */
    UserPromptHandler(const UserPromptHandler &) = delete;

    /**
     * @brief Deleted copy assignment (move-only resource)
     */
    auto operator=(const UserPromptHandler &) -> UserPromptHandler & = delete;

    /**
     * @brief Update policy configuration at runtime
     *
     * Thread-safe. Each prompt uses the policy snapshot loaded when it is
     * handled.
     *
     * @param new_config New policy configuration to apply
     *
     * Usage:
     * @code
     * handler.set_policy(UserPromptHandlerConfig::dismiss_all());
     * @endcode
     */
    void set_policy(UserPromptHandlerConfig new_config);

    /**
     * @brief Check if subscription is active
     *
     * @return true if handler is subscribed to events, false otherwise
     *
     * @see [[nodiscard]] - Result should not be ignored
     */
    [[nodiscard]] auto is_active() const -> bool;

  private:
    /**
     * @brief Private constructor (C.45 - use factory method)
     *
     * @param client Shared pointer to Client
     * @param config Policy configuration
     */
    UserPromptHandler(std::shared_ptr<Client> client,
                      UserPromptHandlerConfig config);

    struct State;
    [[nodiscard]] static auto
    make_opened_event_callback(std::weak_ptr<State> state)
        -> std::function<void(const boost::json::object &)>;
    [[nodiscard]] static auto
    make_closed_event_callback(std::weak_ptr<State> state)
        -> std::function<void(const boost::json::object &)>;

    std::shared_ptr<State> state_;
    std::shared_ptr<bidi::core::BiDiSession::Subscription> opened_subscription_;
    std::shared_ptr<bidi::core::BiDiSession::Subscription> closed_subscription_;
};

} // namespace bidi

namespace bidi {

/**
 * @brief Convert JSON object to UserPromptOpenedParameters
 *
 * Extracts fields from browsingContext.userPromptOpened event params.
 * Follows defensive parsing: validates all required fields, gracefully handles
 * optional fields.
 *
 * @param obj JSON object from BiDi event
 * @return Strongly-typed parameters struct
 * @throws std::runtime_error if required fields are missing or invalid
 */
auto from_json_prompt_opened(const boost::json::object &obj)
    -> types::browsing_context::UserPromptOpenedParameters {
    types::browsing_context::UserPromptOpenedParameters params;

    // Required: context (BrowsingContextId)
    const auto *context_ptr = obj.if_contains("context");
    if (!context_ptr || !context_ptr->is_string()) {
        throw std::runtime_error(
            "UserPromptOpenedParameters: missing or invalid 'context' field");
    }
    params.context = std::string(context_ptr->as_string().c_str());

    // Required: handler (UserPromptAction)
    const auto *handler_ptr = obj.if_contains("handler");
    if (!handler_ptr || !handler_ptr->is_string()) {
        throw std::runtime_error(
            "UserPromptOpenedParameters: missing or invalid 'handler' field");
    }
    params.handler =
        boost::json::value_to<types::session::UserPromptAction>(*handler_ptr);

    // Required: message
    const auto *message_ptr = obj.if_contains("message");
    if (!message_ptr || !message_ptr->is_string()) {
        throw std::runtime_error(
            "UserPromptOpenedParameters: missing or invalid 'message' field");
    }
    params.message = std::string(message_ptr->as_string().c_str());

    // Required: type (UserPromptType)
    const auto *type_ptr = obj.if_contains("type");
    if (!type_ptr || !type_ptr->is_string()) {
        throw std::runtime_error(
            "UserPromptOpenedParameters: missing or invalid 'type' field");
    }
    params.type =
        boost::json::value_to<types::browsing_context::UserPromptType>(
            *type_ptr);

    // Optional: defaultValue (only for "prompt" type)
    const auto *default_value_ptr = obj.if_contains("defaultValue");
    if (default_value_ptr != nullptr && default_value_ptr->is_string()) {
        params.default_value =
            std::string(default_value_ptr->as_string().c_str());
    }

    return params;
}

/**
 * @brief Convert JSON object to UserPromptClosedParameters
 *
 * Extracts fields from browsingContext.userPromptClosed event params.
 * Follows defensive parsing: validates all required fields, gracefully handles
 * optional fields.
 *
 * @param obj JSON object from BiDi event
 * @return Strongly-typed parameters struct
 * @throws std::runtime_error if required fields are missing or invalid
 */
auto from_json_prompt_closed(const boost::json::object &obj)
    -> types::browsing_context::UserPromptClosedParameters {
    types::browsing_context::UserPromptClosedParameters params;

    // Required: context (BrowsingContextId)
    const auto *context_ptr = obj.if_contains("context");
    if (!context_ptr || !context_ptr->is_string()) {
        throw std::runtime_error(
            "UserPromptClosedParameters: missing or invalid 'context' field");
    }
    params.context = std::string(context_ptr->as_string().c_str());

    // Required: accepted (bool)
    const auto *accepted_ptr = obj.if_contains("accepted");
    if (!accepted_ptr || !accepted_ptr->is_bool()) {
        throw std::runtime_error(
            "UserPromptClosedParameters: missing or invalid 'accepted' field");
    }
    params.accepted = accepted_ptr->as_bool();

    // Required: type (UserPromptType)
    const auto *type_ptr = obj.if_contains("type");
    if (!type_ptr || !type_ptr->is_string()) {
        throw std::runtime_error(
            "UserPromptClosedParameters: missing or invalid 'type' field");
    }
    params.type =
        boost::json::value_to<types::browsing_context::UserPromptType>(
            *type_ptr);

    // Optional: userText
    const auto *user_text_ptr = obj.if_contains("userText");
    if (user_text_ptr != nullptr && user_text_ptr->is_string()) {
        params.user_text = std::string(user_text_ptr->as_string().c_str());
    }

    return params;
}

// ======================== UserPromptHandler Implementation
// ========================

struct UserPromptHandler::State {
    State(std::shared_ptr<Client> client, UserPromptHandlerConfig config)
        : client(std::move(client)),
          config(std::make_shared<const UserPromptHandlerConfig>(
              std::move(config))) {}

    void handle_prompt(
        const types::browsing_context::UserPromptOpenedParameters &params);

    const std::shared_ptr<Client> client;
    std::atomic<std::shared_ptr<const UserPromptHandlerConfig>> config;
};

UserPromptHandler::UserPromptHandler(std::shared_ptr<Client> client,
                                     UserPromptHandlerConfig config)
    : state_(std::make_shared<State>(std::move(client), std::move(config))) {}

auto UserPromptHandler::create(std::shared_ptr<Client> client,
                               UserPromptHandlerConfig config)
    -> Task<std::shared_ptr<UserPromptHandler>> {
    auto handler = std::shared_ptr<UserPromptHandler>(
        new UserPromptHandler(std::move(client), std::move(config)));
    const auto weak = std::weak_ptr(handler->state_);

    return handler->state_->client
        ->set_event_handler_subscription(ids::events::bc_userPromptClosed,
                                         make_closed_event_callback(weak))
        .and_then([handler, weak](auto closed_subscription) {
            handler->closed_subscription_ = std::move(closed_subscription);
            return handler->state_->client
                ->set_event_handler_subscription(
                    ids::events::bc_userPromptOpened,
                    make_opened_event_callback(weak))
                .map([handler](auto opened_subscription) {
                    handler->opened_subscription_ =
                        std::move(opened_subscription);
                    return handler;
                });
        });
}

void UserPromptHandler::set_policy(UserPromptHandlerConfig new_config) {
    if (state_) {
        state_->config.store(std::make_shared<const UserPromptHandlerConfig>(
            std::move(new_config)));
    }
}

auto UserPromptHandler::is_active() const -> bool {
    return opened_subscription_ && opened_subscription_->is_active() &&
           closed_subscription_ && closed_subscription_->is_active();
}

/**
 * @brief Internal: apply policy to opened prompt
 *
 * Zero-cost policy dispatch via switch statement (no virtual calls).
 * Uses fire-and-forget pattern via .finally() for async prompt handling.
 *
 * @param params Strongly-typed prompt opened parameters
 *
 * Policy behavior:
 * - AcceptAll: Sends handleUserPrompt with accept=true
 * - DismissAll: Sends handleUserPrompt with accept=false
 * - IgnoreAll: No-op (manual handling required)
 * - Custom: Invokes callback, sends resolution if provided
 *
 * @see ES.28 - Use switch for enums (exhaustive handling)
 */
void UserPromptHandler::State::handle_prompt(
    const types::browsing_context::UserPromptOpenedParameters &params) {
    using types::browsing_context::UserPromptResolution;
    const auto policy = config.load();
    logging::log_debug(
        "UserPromptHandler: Handling prompt in context '" + params.context +
        "' of type " +
        std::string(types::browsing_context::to_string(params.type)) +
        " with policy " +
        std::string(
            (policy->policy == UserPromptPolicy::AcceptAll    ? "AcceptAll"
             : policy->policy == UserPromptPolicy::DismissAll ? "DismissAll"
             : policy->policy == UserPromptPolicy::IgnoreAll  ? "IgnoreAll"
                                                              : "Custom")));

    // Zero-cost policy dispatch (switch statement, no virtual calls)
    auto resolution = [&]() -> std::optional<UserPromptResolution> {
        switch (policy->policy) {
        case UserPromptPolicy::AcceptAll:
            return UserPromptResolution{.accept = true,
                                        .user_text = std::nullopt};
        case UserPromptPolicy::DismissAll:
            return UserPromptResolution{.accept = false,
                                        .user_text = std::nullopt};
        case UserPromptPolicy::IgnoreAll:
            return std::nullopt;
        case UserPromptPolicy::Custom:
            if (!policy->custom_handler) {
                return std::nullopt;
            }
            try {
                return (*policy->custom_handler)(params);
            } catch (...) {
                logging::log_error("User prompt callback failed", {},
                                   std::current_exception());
                return std::nullopt;
            }
        }
        return std::nullopt; // Unreachable, but satisfies compiler
    }();

    // Send handleUserPrompt command if resolution provided
    if (resolution) {
        auto task = client->handle_user_prompt(
            params.context, resolution->accept, resolution->user_text);
        // Fire-and-forget: materialize task with .finally() terminal
        task.finally([](const std::optional<boost::system::error_code> &ec,
                        const std::exception_ptr &eptr) {
            if (ec) {
                logging::log_error(std::format(
                    "UserPromptHandler: Failed to send handleUserPrompt: {}",
                    ec->message()));
            }
            if (eptr) {
                try {
                    std::rethrow_exception(eptr);
                } catch (const std::exception &e) {
                    logging::log_error(std::format(
                        "UserPromptHandler: Exception in handleUserPrompt: {}",
                        e.what()));
                } catch (...) {
                    logging::log_error("UserPromptHandler: Unknown exception "
                                       "in handleUserPrompt");
                }
            }
        });
    }
}

/**
 * @brief Handle userPromptClosed event
 *
 * Logs prompt closure for observability. Can be extended for metrics.
 *
 * @param params Strongly-typed prompt closed parameters
 */
static void on_prompt_closed(
    const types::browsing_context::UserPromptClosedParameters &params) {

    // Log prompt closure for observability
    logging::log_info(std::format(
        "UserPromptHandler: Prompt closed in context '{}', type: {}, accepted: "
        "{}{}",
        params.context, types::browsing_context::to_string(params.type),
        params.accepted,
        params.user_text ? std::format(", userText: '{}'", *params.user_text)
                         : ""));
}

/**
 * @brief Create event handler callback for userPromptOpened
 *
 * Extracts lambda logic to reduce cognitive complexity in create() method.
 * Handles JSON parsing and delegates to handle_prompt().
 *
 * @param weak_state Weak pointer to handler instance (prevents circular ref)
 * @return Event handler callback function
 */
auto UserPromptHandler::make_opened_event_callback(
    std::weak_ptr<State> weak_state)
    -> std::function<void(const boost::json::object &)> {

    return [weak_state =
                std::move(weak_state)](const boost::json::object &params) {
        logging::log_debug(
            "UserPromptHandler: Received userPromptOpened event");
        if (auto state = weak_state.lock()) {
            try {
                auto parsed = from_json_prompt_opened(params);
                // Post to client's executor to call member safely
                boost::asio::post(state->client->get_executor(),
                                  [weak_state, parsed = std::move(parsed)] {
                                      if (auto owner = weak_state.lock()) {
                                          owner->handle_prompt(parsed);
                                      }
                                  });
            } catch (const std::exception &e) {
                logging::log_error(std::format(
                    "UserPromptHandler: Failed to parse opened event: {}",
                    e.what()));
            } catch (...) {
                logging::log_error(
                    "UserPromptHandler: Unknown error parsing opened event");
            }
        }
    };
}

/**
 * @brief Create event handler callback for userPromptClosed
 *
 * Extracts lambda logic to reduce cognitive complexity in create() method.
 * Handles JSON parsing and delegates to on_prompt_closed().
 *
 * @param weak_state Weak pointer to handler instance (prevents circular ref)
 * @return Event handler callback function
 */
auto UserPromptHandler::make_closed_event_callback(
    std::weak_ptr<State> weak_state)
    -> std::function<void(const boost::json::object &)> {

    return [weak_state =
                std::move(weak_state)](const boost::json::object &params) {
        logging::log_debug(
            "UserPromptHandler: Received userPromptClosed event");
        if (auto state = weak_state.lock()) {
            try {
                auto parsed = from_json_prompt_closed(params);
                boost::asio::post(state->client->get_executor(),
                                  [weak_state, parsed = std::move(parsed)] {
                                      if (weak_state.lock()) {
                                          on_prompt_closed(parsed);
                                      }
                                  });
            } catch (const std::exception &e) {
                logging::log_error(std::format(
                    "UserPromptHandler: Failed to parse closed event: {}",
                    e.what()));
            } catch (...) {
                logging::log_error(
                    "UserPromptHandler: Unknown error parsing closed event");
            }
        }
    };
}

} // namespace bidi
