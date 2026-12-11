// src/bidi_client.cpp — High-level BiDi Client implementation
#include "bidi/client.hpp"
#include "bidi/connection_builder.hpp"
#include "bidi/core.hpp"
#include "bidi/ids.hpp"
#include "bidi/logging.hpp"
#include "bidi/resilience.hpp"
#include "bidi/script_eval.hpp"
#include "bidi_methods.hpp"
#include <format>
#include <memory>
#include <utility>

namespace bidi {

namespace {
template <class T, class Decode>
auto response_completion(Task<T> result, Decode decode) {
    return [result,
            decode = std::move(decode)](core::ParsedResponse response) mutable {
        if (response.error_code_raw == "cancelled") {
            result.fail(boost::asio::error::make_error_code(
                boost::asio::error::operation_aborted));
        } else if (response.timeout_expired) {
            result.fail(boost::asio::error::make_error_code(
                boost::asio::error::timed_out));
        } else {
            try {
                decode(result, std::move(response));
            } catch (...) {
                result.fail(std::current_exception());
            }
        }
    };
}

template <class T, class Decode>
auto request_task(
    std::shared_ptr<core::BiDiSession> session, std::string_view method,
    const boost::json::object &params, Decode decode, std::source_location loc,
    std::chrono::milliseconds timeout = core::BiDiSession::kDefaultTimeout)
    -> Task<T> {
    auto executor = session->get_executor();
    return Task<T>::defer(
        executor,
        [session = std::move(session), method = std::string(method),
         params = boost::json::object(params, boost::json::storage_ptr{}),
         decode = std::move(decode), loc, timeout](Task<T> result) mutable {
            session->send_command(
                method, params, response_completion(result, std::move(decode)),
                timeout, loc, result.get_stop_token());
        },
        loc);
}
auto script_response_handler(script::script_eval_policy policy) {
    return [policy](Task<script::ScriptEvalOutcome> task,
                    const core::ParsedResponse &response) {
        if (!response.is_success) {
            throw std::runtime_error(response.method +
                                     " failed: " + response.error_code_raw +
                                     " - " + response.error_message);
        }
        auto decision = script::apply_policy(response, policy);
        if (decision.action ==
            script::PolicyApplicationResult::Action::throw_exception) {
            throw script::ScriptEvaluateException(
                std::move(decision.exception));
        }
        task.fulfill(std::move(decision.outcome));
    };
}
} // namespace

// ======================== Client Implementation ========================

Client::Client(std::shared_ptr<core::BiDiSession> session)
    : session_(std::move(session)) {}

Client::~Client() noexcept {
    if (http_session_ && session_) {
        try {
            session_->async_disconnect(boost::asio::bind_executor(
                webdriver::global_thread_pool().get_executor(),
                [owner = std::move(http_session_)](boost::system::error_code) {
                    (void)owner;
                }));
        } catch (...) {
            logging::log_error("Could not schedule owned session shutdown", {},
                               std::current_exception());
        }
    }
}

auto ConnectionBuilder::connect(
    boost::asio::io_context &ioc) && -> Task<Client::Ptr> {
    if (existing_websocket_) {
        return Client::connect(ioc, *existing_websocket_);
    }

    using Result = Task<Client::Ptr>;
    return Result::defer(ioc.get_executor(), [builder = std::move(*this),
                                              &ioc](Result result) mutable {
        if (result.get_stop_token().stop_requested()) {
            result.fail(boost::asio::error::make_error_code(
                boost::asio::error::operation_aborted));
            return;
        }
        auto work = boost::asio::make_work_guard(ioc.get_executor());
        boost::asio::post(
            webdriver::global_thread_pool(),
            [builder = std::move(builder), &ioc, result,
             work = std::move(work)]() mutable {
                try {
                    const auto stop = result.get_stop_token();
                    if (stop.stop_requested()) {
                        result.fail(boost::asio::error::make_error_code(
                            boost::asio::error::operation_aborted));
                        return;
                    }

                    auto [url, session_guard] =
                        std::move(builder).get_websocket_url();
                    if (stop.stop_requested()) {
                        session_guard.reset();
                        result.fail(boost::asio::error::make_error_code(
                            boost::asio::error::operation_aborted));
                        return;
                    }

                    auto connection = Client::connect(ioc, url);
                    asyncx::detail::pipe_completion(
                        std::move(connection), result,
                        [owner = std::move(session_guard),
                         work = std::move(work)](
                            Result target, std::optional<Client::Ptr> client,
                            std::optional<asyncx::EC> error,
                            std::exception_ptr failure) mutable {
                            if (client) {
                                (*client)->http_session_ = std::move(owner);
                                target.fulfill(std::move(*client));
                                return;
                            }

                            boost::asio::post(
                                webdriver::global_thread_pool(),
                                [rollback = std::move(owner),
                                 work = std::move(work), target, error,
                                 failure]() mutable {
                                    rollback.reset();
                                    asyncx::detail::forward_failure(
                                        target, error, failure);
                                });
                        });
                } catch (...) {
                    if (result.get_stop_token().stop_requested()) {
                        result.fail(boost::asio::error::make_error_code(
                            boost::asio::error::operation_aborted));
                    } else {
                        result.fail(std::current_exception());
                    }
                }
            });
    });
}

auto Client::connect(boost::asio::io_context &ioc,
                     std::string_view websocket_url, std::source_location loc)
    -> Task<Client::Ptr> {
    return Task<Ptr>::defer(
        ioc.get_executor(),
        [&ioc, url = std::string(websocket_url)](Task<Ptr> result) {
            if (result.get_stop_token().stop_requested()) {
                result.fail(boost::asio::error::make_error_code(
                    boost::asio::error::operation_aborted));
                return;
            }
            auto transport = std::make_shared<core::WebSocketClient>(ioc);
            auto session = std::make_shared<core::BiDiSession>(transport);
            session->start_with_stop(
                url,
                [result, session](boost::system::error_code ec) {
                    if (ec == boost::asio::error::operation_aborted ||
                        result.get_stop_token().stop_requested()) {
                        const auto cancelled =
                            boost::asio::error::make_error_code(
                                boost::asio::error::operation_aborted);
                        if (!ec) {
                            session->async_disconnect(
                                [result, cancelled](boost::system::error_code) {
                                    result.fail(cancelled);
                                });
                        } else {
                            result.fail(cancelled);
                        }
                        return;
                    }
                    if (ec) {
                        result.fail(std::make_exception_ptr(std::runtime_error(
                            "Failed to connect to BiDi WebSocket: " +
                            ec.message())));
                        return;
                    }
                    result.fulfill(std::make_shared<Client>(session));
                },
                result.get_stop_token());
        },
        loc);
}

auto Client::get_executor() const -> boost::asio::any_io_executor {
    return session_->get_executor();
}

auto Client::command_error(const core::ParsedResponse &response) noexcept
    -> boost::system::error_code {
    if (response.timeout_expired) {
        return boost::asio::error::timed_out;
    }
    if (response.error_code_raw == "cancelled" ||
        response.error_code_raw == "shutdown") {
        return boost::asio::error::operation_aborted;
    }
    if (response.error_code_raw == "protocol_error") {
        return make_error_code(boost::system::errc::protocol_error);
    }
    return make_error_code(boost::system::errc::io_error);
}

auto Client::cleanup_command(std::string_view method,
                             boost::json::object params, ErrorCode already_gone,
                             const std::source_location &loc) -> Task<void> {
    return Task<void>::defer(
        session_->get_executor(),
        [session = session_, method = std::string(method),
         params =
             boost::json::object(std::move(params), boost::json::storage_ptr{}),
         already_gone, loc](Task<void> result) mutable {
            session->queue_command(
                std::move(method), std::move(params),
                [result, already_gone](core::ParsedResponse response) {
                    if (response.is_success ||
                        response.error_code_raw ==
                            types::core::to_string(already_gone)) {
                        result.fulfill();
                    } else if (response.timeout_expired) {
                        result.fail(boost::asio::error::make_error_code(
                            boost::asio::error::timed_out));
                    } else {
                        result.fail(std::make_exception_ptr(std::runtime_error(
                            response.method +
                            " failed: " + response.error_code_raw + " - " +
                            response.error_message)));
                    }
                },
                std::chrono::seconds(2), loc, result.get_stop_token(), true);
        },
        loc);
}

template <class T, class Decode>
auto Client::request_read(std::string_view method,
                          const boost::json::object &params, Decode decode,
                          std::source_location loc) const -> Task<T> {
    if (!retry_policy_ || retry_policy_->max_attempts <= 1) {
        return request_task<T>(session_, method, params, std::move(decode),
                               loc);
    }

    auto executor = session_->get_executor();
    auto policy = resilience::backoff_policy(*retry_policy_);
    policy.is_retryable = [](const asyncx::EC &ec) {
        return ec == boost::asio::error::timed_out;
    };
    auto operation = retry_with_backoff<T>(
        [session = session_, method = std::string(method),
         params = boost::json::object(params, boost::json::storage_ptr{}),
         decode = std::move(decode),
         loc] { return request_task<T>(session, method, params, decode, loc); },
        executor, policy);
    return Task<T>::defer(
        executor,
        [session = session_, operation = std::move(operation)](Task<T> result) {
            boost::asio::post(session->get_executor(), [session, operation,
                                                        result] {
                if (session->shutdown_requested_ || session->disconnecting_) {
                    result.fail(boost::asio::error::make_error_code(
                        boost::asio::error::operation_aborted));
                    return;
                }
                try {
                    auto stop = std::make_shared<asyncx::detail::StopCallback>(
                        session->retry_stop_.get_token(),
                        [weak = operation.weak()] { weak.try_request_stop(); });
                    asyncx::detail::pipe_completion(
                        operation, result,
                        [session, stop](Task<T> target, std::optional<T> value,
                                        std::optional<asyncx::EC> ec,
                                        std::exception_ptr failure) {
                            if (value) {
                                target.fulfill(std::move(*value));
                            } else {
                                asyncx::detail::forward_failure(target, ec,
                                                                failure);
                            }
                            session->complete_composed_operation();
                        });
                    ++session->active_composed_operations_;
                } catch (...) {
                    result.fail(std::current_exception());
                }
            });
        },
        loc);
}

// ======================== BrowsingContext API ========================

auto Client::create_user_context(const boost::json::object &params,
                                 const std::source_location &loc)
    -> Task<std::string> {
    return request_task<std::string>(
        session_, bidi::ids::methods::browser_createUserContext, params,
        [](Task<std::string> result,
           const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browser.createUserContext failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }
            const auto *context_it = response.result.find("userContext");
            if (context_it != response.result.end() &&
                context_it->value().is_string()) {
                result.fulfill(context_it->value().as_string().c_str());
            } else {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "Invalid browser.createUserContext response")));
            }
        },
        loc);
}

auto Client::create_context(commands::browsing_context::CreateType type,
                            const std::source_location &loc)
    -> Task<std::string> {
    auto params = commands::browsing_context::create(type);
    return request_task<std::string>(
        session_, bidi::ids::methods::bc_create, params,
        [](Task<std::string> result,
           const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.create failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }
            const auto *context_it = response.result.find("context");
            if (context_it != response.result.end() &&
                context_it->value().is_string()) {
                result.fulfill(context_it->value().as_string().c_str());
            } else {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "Invalid browsingContext.create response")));
            }
        },
        loc);
}

auto Client::navigate(std::string_view context, std::string_view url,
                      commands::browsing_context::ReadinessState wait,
                      const std::source_location &loc) -> Task<std::string> {
    auto params = commands::browsing_context::navigate(context, url, wait);
    return request_task<std::string>(
        session_, bidi::ids::methods::bc_navigate, params,
        [url = std::string(url)](Task<std::string> result,
                                 const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.navigate failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }
            const auto *url_it = response.result.find("url");
            if (url_it != response.result.end() &&
                url_it->value().is_string()) {
                result.fulfill(url_it->value().as_string().c_str());
            } else {
                result.fulfill(std::move(url));
            }
        },
        loc);
}

auto Client::reload(std::string_view context, bool ignore_cache,
                    commands::browsing_context::ReadinessState wait,
                    const std::source_location &loc) -> Task<std::string> {
    auto params =
        commands::browsing_context::reload(context, ignore_cache, wait);
    return request_task<std::string>(
        session_, "browsingContext.reload", params,
        [](Task<std::string> result,
           const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.reload failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }
            const auto *url_it = response.result.find("url");
            if (url_it != response.result.end() &&
                url_it->value().is_string()) {
                result.fulfill(std::string(url_it->value().as_string()));
            } else {
                result.fulfill(std::string{});
            }
        },
        loc);
}

auto Client::activate(std::string_view context, const std::source_location &loc)
    -> Task<void> {
    auto params = commands::browsing_context::activate(context);
    return request_task<void>(
        session_, "browsingContext.activate", params,
        [](Task<void> result, const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.activate failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }
            result.fulfill();
        },
        loc);
}

auto Client::close_context(std::string_view context,
                           const std::source_location &loc) -> Task<bool> {
    auto params = commands::browsing_context::close(context);
    return request_task<bool>(
        session_, bidi::ids::methods::bc_close, params,
        [](Task<bool> result, const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.close failed: " + response.error_code_raw +
                    " - " + response.error_message)));
                return;
            }
            result.fulfill(true);
        },
        loc);
}

auto Client::get_context_tree(std::string_view root,
                              const std::source_location &loc)
    -> Task<boost::json::object> {
    auto params = commands::browsing_context::get_tree(root);
    return request_read<boost::json::object>(
        bidi::ids::methods::bc_getTree, params,
        [](Task<boost::json::object> result,
           const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.getTree failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }
            result.fulfill(response.result);
        },
        loc);
}

auto Client::handle_user_prompt(std::string_view context,
                                std::optional<bool> accept,
                                std::optional<std::string_view> user_text,
                                const std::source_location &loc) -> Task<void> {
    auto params = commands::browsing_context::handle_user_prompt(
        context, accept, user_text);
    return request_task<void>(
        session_, bidi::ids::methods::bc_handleUserPrompt, params,
        [](Task<void> result, const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.handleUserPrompt failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }
            result.fulfill();
        },
        loc);
}

auto Client::locate_nodes(std::string_view context,
                          const types::browsing_context::Locator &locator,
                          std::optional<std::uint64_t> max_node_count,
                          std::optional<std::string_view> sandbox,
                          std::optional<std::vector<std::string>> start_nodes,
                          const std::source_location &loc)
    -> Task<std::vector<types::script::NodeRemoteValue>> {
    auto params = commands::browsing_context::locate_nodes(
        context, locator, max_node_count, sandbox, std::move(start_nodes));
    return request_read<std::vector<types::script::NodeRemoteValue>>(
        bidi::ids::methods::bc_locateNodes, params,
        [](Task<std::vector<types::script::NodeRemoteValue>> result,
           const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.locateNodes failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }

            // Parse nodes array from response
            std::vector<types::script::NodeRemoteValue> nodes;
            const auto *nodes_it = response.result.find("nodes");
            if (nodes_it == response.result.end() ||
                !nodes_it->value().is_array()) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.locateNodes: missing or invalid 'nodes' "
                    "array in response")));
                return;
            }

            const auto &nodes_array = nodes_it->value().as_array();
            nodes.reserve(nodes_array.size());

            for (const auto &node_value : nodes_array) {
                try {
                    if (!node_value.is_object()) {
                        logging::log_warning(
                            "browsingContext.locateNodes: skipping non-object "
                            "node entry");
                        continue;
                    }

                    const auto &node_obj = node_value.as_object();
                    types::script::NodeRemoteValue node;

                    // Extract handle (optional)
                    const auto *handle_it = node_obj.find("handle");
                    if (handle_it != node_obj.end() &&
                        handle_it->value().is_string()) {
                        node.handle =
                            std::string(handle_it->value().as_string());
                    }

                    // Extract internalId (optional)
                    const auto *internal_id_it = node_obj.find("internalId");
                    if (internal_id_it != node_obj.end() &&
                        internal_id_it->value().is_string()) {
                        node.internal_id =
                            std::string(internal_id_it->value().as_string());
                    }

                    // Extract sharedId (optional)
                    const auto *shared_id_it = node_obj.find("sharedId");
                    if (shared_id_it != node_obj.end() &&
                        shared_id_it->value().is_string()) {
                        node.shared_id =
                            std::string(shared_id_it->value().as_string());
                    }

                    // Extract nodeType (optional)
                    const auto *node_type_it = node_obj.find("nodeType");
                    if (node_type_it != node_obj.end() &&
                        node_type_it->value().is_string()) {
                        node.node_type =
                            std::string(node_type_it->value().as_string());
                    }

                    // Extract localName (optional)
                    const auto *local_name_it = node_obj.find("localName");
                    if (local_name_it != node_obj.end() &&
                        local_name_it->value().is_string()) {
                        node.local_name =
                            std::string(local_name_it->value().as_string());
                    }

                    nodes.push_back(std::move(node));
                } catch (const std::exception &e) {
                    // Resilient parsing: log warning but continue processing
                    logging::log_warning(
                        std::format("browsingContext.locateNodes: failed to "
                                    "parse node entry: {}",
                                    e.what()));
                    continue;
                }
            }

            result.fulfill(std::move(nodes));
        },
        loc);
}

auto Client::capture_screenshot(
    std::string_view context, std::optional<std::string_view> origin,
    std::optional<types::browsing_context::ImageFormat> format,
    std::optional<types::browsing_context::ClipRectangle> clip,
    const std::source_location &loc) -> Task<std::string> {
    auto params = commands::browsing_context::capture_screenshot(
        context, origin,
        format ? std::move(format) : default_screenshot_format_,
        std::move(clip));
    return request_read<std::string>(
        bidi::ids::methods::bc_captureScreenshot, params,
        [](Task<std::string> result,
           const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.captureScreenshot failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }

            const auto *data_it = response.result.find("data");
            if (data_it == response.result.end() ||
                !data_it->value().is_string()) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "browsingContext.captureScreenshot: missing 'data' string "
                    "in response")));
                return;
            }

            result.fulfill(std::string(data_it->value().as_string().c_str()));
        },
        loc);
}

// ======================== Script API ========================

void Client::apply_script_defaults(boost::json::object &params) const {
    if (default_script_ownership_) {
        params["resultOwnership"] =
            types::script::to_string(*default_script_ownership_);
    }
    if (default_serialization_) {
        params["serializationOptions"] =
            boost::json::value_from(*default_serialization_);
    }
}

auto Client::evaluate(std::string_view expression, std::string_view context,
                      bool await_promise, const std::source_location &loc)
    -> Task<boost::json::object> {
    commands::script::Target target{.context = context, .sandbox = {}};
    auto params = commands::script::evaluate(expression, target, await_promise);
    apply_script_defaults(params);
    return request_task<boost::json::object>(
        session_, bidi::ids::methods::script_evaluate, params,
        [](Task<boost::json::object> result,
           const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "script.evaluate failed: " + response.error_code_raw +
                    " - " + response.error_message)));
                return;
            }
            result.fulfill(response.result);
        },
        loc);
}

auto Client::evaluate(std::string_view expression, std::string_view context,
                      script::script_eval_policy policy, bool await_promise,
                      const std::source_location &loc)
    -> Task<script::ScriptEvalOutcome> {
    commands::script::Target target{.context = context, .sandbox = {}};
    auto params = commands::script::evaluate(expression, target, await_promise);
    apply_script_defaults(params);
    return request_task<script::ScriptEvalOutcome>(
        session_, bidi::ids::methods::script_evaluate, params,
        script_response_handler(policy), loc);
}

auto Client::call_function(std::string_view function_declaration,
                           std::string_view context,
                           boost::json::array arguments, bool await_promise,
                           const std::source_location &loc)
    -> Task<boost::json::object> {
    commands::script::Target target{.context = context, .sandbox = {}};
    auto params = commands::script::call_function(
        function_declaration, target, std::move(arguments), await_promise);
    apply_script_defaults(params);
    return request_task<boost::json::object>(
        session_, bidi::ids::methods::script_callFunction, params,
        [](Task<boost::json::object> result,
           core::ParsedResponse response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "script.callFunction failed: " + response.error_code_raw +
                    " - " + response.error_message)));
                return;
            }
            result.fulfill(std::move(response.result));
        },
        loc);
}

auto Client::call_function(std::string_view function_declaration,
                           std::string_view context,
                           boost::json::array arguments,
                           script::script_eval_policy policy,
                           bool await_promise, const std::source_location &loc)
    -> Task<script::ScriptEvalOutcome> {
    commands::script::Target target{.context = context, .sandbox = {}};
    auto params = commands::script::call_function(
        function_declaration, target, std::move(arguments), await_promise);
    apply_script_defaults(params);
    return call_function_command(std::move(params), policy,
                                 core::BiDiSession::kDefaultTimeout, loc);
}

auto Client::call_function_command(boost::json::object params,
                                   script::script_eval_policy policy,
                                   std::chrono::milliseconds timeout,
                                   const std::source_location &loc)
    -> Task<script::ScriptEvalOutcome> {
    return request_task<script::ScriptEvalOutcome>(
        session_, bidi::ids::methods::script_callFunction, params,
        script_response_handler(policy), loc, timeout);
}

auto Client::add_preload_script(std::string_view function_declaration,
                                boost::json::array arguments,
                                std::string_view sandbox,
                                const std::source_location &loc)
    -> Task<std::string> {
    auto params = commands::script::add_preload_script(
        function_declaration, std::move(arguments), sandbox);
    auto responseHandler = [](Task<std::string> result,
                              const core::ParsedResponse &response) mutable {
        if (!response.is_success) {
            result.fail(std::make_exception_ptr(std::runtime_error(
                std::string("script.addPreloadScript failed: ") +
                response.error_code_raw + " - " + response.error_message)));
            return;
        }
        try {
            auto script_id =
                std::string(response.result.at("script").as_string().c_str());
            result.fulfill(std::move(script_id));
        } catch (const std::exception &e) {
            result.fail(std::make_exception_ptr(std::runtime_error(
                std::string("Failed to parse addPreloadScript response: ") +
                e.what())));
        }
    };
    return request_task<std::string>(session_,
                                     ids::methods::script_addPreloadScript,
                                     params, std::move(responseHandler), loc);
}

auto Client::remove_preload_script(std::string_view script_id,
                                   const std::source_location &loc)
    -> Task<void> {
    auto params = commands::script::remove_preload_script(script_id);
    auto responseHandler = [](Task<void> result,
                              const core::ParsedResponse &response) mutable {
        if (!response.is_success) {
            result.fail(std::make_exception_ptr(std::runtime_error(
                std::string("script.removePreloadScript failed: ") +
                response.error_code_raw + " - " + response.error_message)));
            return;
        }
        result.fulfill();
    };
    return request_task<void>(session_,
                              ids::methods::script_removePreloadScript, params,
                              std::move(responseHandler), loc);
}

// ======================== Network Interception API ========================

auto Client::add_intercept(
    std::vector<types::network::InterceptPhase> phases,
    std::optional<std::vector<std::string>> contexts,
    std::optional<std::vector<types::network::UrlPattern>> url_patterns,
    const std::source_location &loc) -> Task<types::network::InterceptId> {

    types::network::AddInterceptParameters params{
        .phases = std::move(phases),
        .contexts = std::move(contexts),
        .url_patterns = std::move(url_patterns)};

    return request_task<types::network::InterceptId>(
        session_, bidi::ids::methods::net_addIntercept,
        boost::json::value_from(params).as_object(),
        [](Task<types::network::InterceptId> result,
           const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "network.addIntercept failed: " + response.error_code_raw +
                    " - " + response.error_message)));
                return;
            }

            try {
                const auto *intercept_it = response.result.find("intercept");
                if (intercept_it != response.result.end() &&
                    intercept_it->value().is_string()) {
                    result.fulfill(
                        std::string(intercept_it->value().as_string().c_str()));
                } else {
                    result.fail(std::make_exception_ptr(
                        std::runtime_error("network.addIntercept: missing "
                                           "'intercept' field in response")));
                }
            } catch (const std::exception &e) {
                result.fail(
                    std::make_exception_ptr(std::runtime_error(std::format(
                        "Failed to parse network.addIntercept response: {}",
                        e.what()))));
            }
        },
        loc);
}

auto Client::remove_intercept(types::network::InterceptId intercept_id,
                              const std::source_location &loc) -> Task<void> {

    types::network::RemoveInterceptParameters params{
        .intercept = std::move(intercept_id)};

    return request_task<void>(
        session_, bidi::ids::methods::net_removeIntercept,
        boost::json::value_from(params).as_object(),
        [](Task<void> result, const core::ParsedResponse &response) mutable {
            if (!response.is_success) {
                result.fail(std::make_exception_ptr(std::runtime_error(
                    "network.removeIntercept failed: " +
                    response.error_code_raw + " - " + response.error_message)));
                return;
            }
            result.fulfill();
        },
        loc);
}

auto Client::continue_request(
    types::network::RequestId request_id,
    std::optional<types::network::BytesValue> body,
    std::optional<std::vector<types::network::CookieHeader>> cookies,
    std::optional<std::vector<types::network::Header>> headers,
    std::optional<std::string> method, std::optional<std::string> url,
    const std::source_location &loc) -> Task<void> {

    types::network::ContinueRequestParameters params{
        .request = std::move(request_id),
        .body = std::move(body),
        .cookies = std::move(cookies),
        .headers = std::move(headers),
        .method = std::move(method),
        .url = std::move(url)};

    return network_resolution(ids::methods::net_continueRequest,
                              boost::json::value_from(params).as_object(), loc);
}

auto Client::fail_request(types::network::RequestId request_id,
                          const std::source_location &loc) -> Task<void> {

    types::network::FailRequestParameters params{.request =
                                                     std::move(request_id)};

    return network_resolution(ids::methods::net_failRequest,
                              boost::json::value_from(params).as_object(), loc);
}

auto Client::continue_response(
    types::network::RequestId request_id,
    std::optional<std::vector<types::network::SetCookieHeader>> cookies,
    std::optional<types::network::AuthCredentials> credentials,
    std::optional<std::vector<types::network::Header>> headers,
    std::optional<std::string> reason_phrase,
    std::optional<std::uint64_t> status_code, const std::source_location &loc)
    -> Task<void> {

    types::network::ContinueResponseParameters params{
        .request = std::move(request_id),
        .cookies = std::move(cookies),
        .credentials = std::move(credentials),
        .headers = std::move(headers),
        .reason_phrase = std::move(reason_phrase),
        .status_code = status_code};

    return network_resolution(ids::methods::net_continueResponse,
                              boost::json::value_from(params).as_object(), loc);
}

auto Client::provide_response(
    types::network::RequestId request_id,
    std::optional<types::network::BytesValue> body,
    std::optional<std::vector<types::network::SetCookieHeader>> cookies,
    std::optional<std::vector<types::network::Header>> headers,
    std::optional<std::string> reason_phrase,
    std::optional<std::uint64_t> status_code, const std::source_location &loc)
    -> Task<void> {

    types::network::ProvideResponseParameters params{
        .request = std::move(request_id),
        .body = std::move(body),
        .cookies = std::move(cookies),
        .headers = std::move(headers),
        .reason_phrase = std::move(reason_phrase),
        .status_code = status_code};

    return network_resolution(ids::methods::net_provideResponse,
                              boost::json::value_from(params).as_object(), loc);
}

auto Client::continue_with_auth(
    types::network::RequestId request_id, types::network::AuthAction action,
    std::optional<types::network::AuthCredentials> credentials,
    const std::source_location &loc) -> Task<void> {
    return network_auth_resolution(std::move(request_id), action,
                                   std::move(credentials), loc);
}

auto Client::network_auth_resolution(
    types::network::RequestId request_id, types::network::AuthAction action,
    std::optional<types::network::AuthCredentials> credentials,
    const std::source_location &loc,
    std::optional<std::chrono::steady_clock::time_point> deadline)
    -> Task<void> {
    const bool needs_credentials =
        action == types::network::AuthAction::ProvideCredentials;
    if (needs_credentials != credentials.has_value() ||
        (credentials && credentials->type != "password")) {
        auto result = Task<void>::make(get_executor(), loc);
        result.fail(std::make_exception_ptr(std::invalid_argument(
            "Invalid credentials for network.continueWithAuth")));
        return result;
    }

    types::network::ContinueWithAuthParameters params{
        .request = std::move(request_id),
        .action =
            credentials.has_value()
                ? std::variant<types::network::ContinueWithAuthCredentials,
                               types::network::ContinueWithAuthNoCredentials>(
                      types::network::ContinueWithAuthCredentials{
                          .action = action,
                          .credentials = std::move(*credentials)})
                : std::variant<types::network::ContinueWithAuthCredentials,
                               types::network::ContinueWithAuthNoCredentials>(
                      types::network::ContinueWithAuthNoCredentials{
                          .action = action})};

    return network_resolution(ids::methods::net_continueWithAuth,
                              boost::json::value_from(params).as_object(), loc,
                              deadline);
}

auto Client::network_resolution(
    std::string_view method, boost::json::object params,
    const std::source_location &loc,
    std::optional<std::chrono::steady_clock::time_point> deadline)
    -> Task<void> {
    auto decode = [](Task<void> result, const core::ParsedResponse &response) {
        if (!response.is_success) {
            throw std::runtime_error(response.method +
                                     " failed: " + response.error_code_raw +
                                     " - " + response.error_message);
        }
        result.fulfill();
    };
    return Task<void>::defer(
        session_->get_executor(),
        [session = session_, method = std::string(method),
         params =
             boost::json::object(std::move(params), boost::json::storage_ptr{}),
         loc, deadline, decode](Task<void> result) mutable {
            session->queue_command(std::move(method), std::move(params),
                                   response_completion(result, decode),
                                   core::BiDiSession::kDefaultTimeout, loc,
                                   result.get_stop_token(), false, deadline);
        },
        loc);
}

// ======================== Session API ========================

auto Client::subscribe(const std::vector<std::string> &events,
                       const std::vector<std::string> &contexts,
                       const std::source_location &loc)
    -> Task<Client::Subscription> {
    return session_
        ->subscribe_group(commands::session::subscribe(events, contexts), loc)
        .map([](core::BiDiSession::Subscription subscription) {
            return Subscription(std::move(subscription));
        });
}

auto Client::set_event_handler(std::string_view method,
                               std::function<void(boost::json::object)> handler,
                               const std::source_location &loc)
    -> boost::asio::awaitable<void> {
    return set_event_handler_subscription(method, std::move(handler), loc)
        .map([](const auto &subscription) { subscription->release(); })();
}

auto Client::set_event_handler_subscription(
    std::string_view method, std::function<void(boost::json::object)> handler,
    const std::source_location &loc)
    -> asyncx::Async<std::shared_ptr<bidi::core::BiDiSession::Subscription>> {
    return session_->subscribe_event(
        method,
        [handler = std::move(handler)](const core::ParsedEvent &event) {
            handler(event.params);
        },
        loc);
}

// ======================== Cleanup Methods ========================

auto Client::pending_request_count() const -> std::size_t {
    if (!session_) {
        return 0;
    }
    return session_->test_pending_size();
}

void Client::clear_pending_requests() noexcept {
    try {
        if (!session_) {
            return;
        }

        boost::asio::post(session_->get_executor(), [session = session_]() {
            try {
                // Clear pending responses (unsafe outside strand, but we're
                // in the strand now)
                session->cancel_retries();
                session->test_pending_clear();
            } catch (const std::exception &e) {
                logging::log_error(std::format(
                    "Client: exception clearing pending requests: {}",
                    e.what()));
            } catch (...) {
                logging::log_error(
                    "Client: unknown exception clearing pending requests");
            }
        });
    } catch (const std::exception &e) {
        logging::log_error(
            std::format("Client::clear_pending_requests failed: {}", e.what()));
    } catch (...) {
        logging::log_error("Client::clear_pending_requests: unknown exception");
    }
}

void Client::clear_event_handlers() noexcept {
    try {
        if (!session_) {
            return;
        }

        // Access session's event handlers through a posted task to the strand
        boost::asio::post(session_->get_executor(), [session = session_]() {
            try {
                session->test_clear_event_handlers();
                logging::log_error("Client: cleared all event handlers");
            } catch (const std::exception &e) {
                logging::log_error(std::format(
                    "Client: exception clearing event handlers: {}", e.what()));
            } catch (...) {
                logging::log_error(
                    "Client: unknown exception clearing event handlers");
            }
        });
    } catch (const std::exception &e) {
        logging::log_error(
            std::format("Client::clear_event_handlers failed: {}", e.what()));
    } catch (...) {
        logging::log_error("Client::clear_event_handlers: unknown exception");
    }
}

void Client::drain_and_cleanup() noexcept { disconnect(); }

void Client::disconnect() noexcept {
    try {
        if (!session_) {
            return;
        }

        session_->disconnect();
        logging::log_error("Client: disconnected");
    } catch (const std::exception &e) {
        logging::log_error(
            std::format("Client::disconnect failed: {}", e.what()));
    } catch (...) {
        logging::log_error("Client::disconnect: unknown exception");
    }
}

} // namespace bidi
