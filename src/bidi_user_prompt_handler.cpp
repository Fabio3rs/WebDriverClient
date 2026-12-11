// src/bidi_user_prompt_handler.cpp - User prompt handler JSON converters and
// RAII implementation
#include "bidi/client.hpp"
#include "bidi/logging.hpp"
#include "bidi/user_prompt_handler.hpp"
#include "bidi_methods.hpp"
#include <atomic>
#include <boost/json.hpp>
#include <format>
#include <stdexcept>
#include <string>
#include <utility>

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
