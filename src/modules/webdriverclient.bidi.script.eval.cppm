/**
 * @file webdriverclient.bidi.script.eval.cppm
 * @brief Script evaluation result modeling and exception policy utilities.
 *
 * The BiDi `script.evaluate` command can either return a normal result or a
 * structured script exception (that may include a rich stack and details).
 * This header models both outcomes and provides policy-driven helpers used by
 * higher-level APIs to either throw an exception (`ScriptEvaluateException`)
 * or return a `ScriptEvalOutcome` that preserves both the normal value and
 * any exception details.
 *
 * Rationale:
 * - Tests and callers that need robust error handling may prefer to receive
 *   structured exception details instead of relying on textual messages.
 * - The `script_eval_policy` enum controls the behavior: either throw or
 *   return the outcome. This keeps the low-level parsing deterministic and
 *   keeps DX options for different call-sites.
 */

export module webdriverclient.bidi.script.eval;

import std;
export import webdriverclient.bidi.message_types;

export namespace bidi::script {

// Represents a script stack frame (when provided by the BiDi driver)
struct ScriptStackFrame {
    std::string url;                // may be empty
    std::string function_name;      // may be empty
    std::int64_t line_number{-1};   // -1 when absent
    std::int64_t column_number{-1}; // -1 when absent
};

// Full details of a script exception, preserving the raw sub-object
struct ScriptExceptionDetails {
    std::string exception_type; // normalmente "exception"
    std::string text;           // exceptionDetails.text
    std::string value;          // exceptionDetails.exception.value
    std::string name;           // exceptionDetails.exception.className
    std::string error_type;     // exceptionDetails.exception.type
    std::optional<std::int64_t> line_number;    // topo
    std::optional<std::int64_t> column_number;  // topo
    std::vector<ScriptStackFrame> stack_frames; // ordem conforme recebido
    boost::json::object
        raw; // snapshot de exceptionDetails (ou vazio se inexistente)
};

// Script evaluation policy for exception handling
enum class script_eval_policy : std::uint8_t {
    throw_on_script_exception,
    return_outcome
};

// Composite optional result (used when policy == return_outcome)
struct ScriptEvalOutcome {
    boost::json::value result; // normal value (if no exception)
    std::optional<ScriptExceptionDetails>
        exception;           // present if the script threw
    boost::json::object raw; // sempre: response.result original
    [[nodiscard]] auto has_exception() const noexcept -> bool {
        return exception.has_value();
    }
};

// Specialized exception containing full details
class ScriptEvaluateException : public std::runtime_error {
    ScriptExceptionDetails details_;

  public:
    explicit ScriptEvaluateException(ScriptExceptionDetails details)
        : std::runtime_error(details.text.empty() ? "script evaluate exception"
                                                  : details.text),
          details_(std::move(details)) {}
    [[nodiscard]] auto details() const noexcept
        -> const ScriptExceptionDetails & {
        return details_;
    }
};

// Internal API: detect whether result represents a script exception
[[nodiscard]] auto
is_script_exception_result(const boost::json::object &result) noexcept -> bool;

// Internal API: parse ScriptExceptionDetails from a result whose type ==
// "exception"
[[nodiscard]] auto parse_script_exception(const boost::json::object &result)
    -> ScriptExceptionDetails;

// Internal helper structure used by the evaluate overload to apply policy.
struct PolicyApplicationResult {
    enum class Action : std::uint8_t { fulfill, throw_exception };
    Action action{Action::fulfill};
    ScriptEvalOutcome outcome;        // valid when action == fulfill
    ScriptExceptionDetails exception; // valid when action == throw_exception
};

[[nodiscard]] auto apply_policy(const core::ParsedResponse &response,
                                script_eval_policy policy)
    -> PolicyApplicationResult;

} // namespace bidi::script

namespace bidi::script {

namespace { // helpers locais

inline const boost::json::value *
try_find_value(const boost::json::object &object,
               std::string_view key) noexcept {
    const auto *const iter = object.find(key);
    if (iter == object.end()) {
        return nullptr;
    }
    return &iter->value();
}

inline std::string get_string_or_empty(const boost::json::object &object,
                                       std::string_view key) {
    if (const auto *value_ptr = try_find_value(object, key);
        value_ptr != nullptr && value_ptr->is_string()) {
        const auto &text = value_ptr->as_string();
        return std::string(text.data(), text.size());
    }
    return {};
}

inline const boost::json::object *
get_object_ptr(const boost::json::object &object,
               std::string_view key) noexcept {
    if (const auto *value_ptr = try_find_value(object, key);
        value_ptr != nullptr && value_ptr->is_object()) {
        return &value_ptr->as_object();
    }
    return nullptr;
}

inline const boost::json::array *
get_array_ptr(const boost::json::object &object,
              std::string_view key) noexcept {
    if (const auto *value_ptr = try_find_value(object, key);
        value_ptr != nullptr && value_ptr->is_array()) {
        return &value_ptr->as_array();
    }
    return nullptr;
}

inline std::optional<std::int64_t>
get_int_opt(const boost::json::object &object, std::string_view key) noexcept {
    if (const auto *value_ptr = try_find_value(object, key);
        value_ptr != nullptr && value_ptr->is_int64()) {
        return value_ptr->as_int64();
    }
    return std::nullopt;
}

} // namespace

bool is_script_exception_result(const boost::json::object &result) noexcept {
    const auto *const iter = result.find("type");
    if (iter == result.end()) {
        return false;
    }
    const auto &type_value = iter->value();
    return type_value.is_string() && type_value.as_string() == "exception";
}

ScriptExceptionDetails
parse_script_exception(const boost::json::object &result) {
    ScriptExceptionDetails det;
    det.exception_type = get_string_or_empty(result, "type");
    if (const auto *details = get_object_ptr(result, "exceptionDetails")) {
        det.raw = *details; // snapshot
        det.text = get_string_or_empty(*details, "text");
        if (const auto *inner = get_object_ptr(*details, "exception")) {
            det.value = get_string_or_empty(*inner, "value");
            det.name = get_string_or_empty(*inner, "className");
            det.error_type = get_string_or_empty(*inner, "type");
        }
        det.line_number = get_int_opt(*details, "lineNumber");
        det.column_number = get_int_opt(*details, "columnNumber");
        const auto *stack = get_object_ptr(*details, "stackTrace");
        const auto *frames = stack ? get_array_ptr(*stack, "callFrames")
                                   : get_array_ptr(*details, "stackTrace");
        if (frames) {
            det.stack_frames.reserve(frames->size());
            for (const auto &frame_value : *frames) {
                if (!frame_value.is_object()) {
                    continue;
                }
                const auto &frame_obj = frame_value.as_object();
                ScriptStackFrame frame_record;
                frame_record.url = get_string_or_empty(frame_obj, "url");
                frame_record.function_name =
                    get_string_or_empty(frame_obj, "functionName");
                if (auto ln = get_int_opt(frame_obj, "lineNumber")) {
                    frame_record.line_number = *ln;
                }
                if (auto cn = get_int_opt(frame_obj, "columnNumber")) {
                    frame_record.column_number = *cn;
                }
                det.stack_frames.push_back(std::move(frame_record));
            }
        }
    } else {
        // Sem subobjeto: manter raw vazio mas ainda classificar
    }
    return det;
}

PolicyApplicationResult apply_policy(const core::ParsedResponse &response,
                                     script_eval_policy policy) {
    PolicyApplicationResult policy_result;
    if (!response.is_success) {
        return policy_result; // caller decidirá lançar erro de protocolo
    }
    const bool is_exc = is_script_exception_result(response.result);
    if (!is_exc) {
        policy_result.outcome.result = response.result;
        policy_result.outcome.raw = response.result;
        return policy_result;
    }
    auto details = parse_script_exception(response.result);
    if (policy == script_eval_policy::throw_on_script_exception) {
        policy_result.action = PolicyApplicationResult::Action::throw_exception;
        policy_result.exception = std::move(details);
    } else {
        policy_result.outcome.exception = std::move(details);
        policy_result.outcome.raw = response.result;
    }
    return policy_result;
}

} // namespace bidi::script
