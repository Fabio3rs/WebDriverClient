#pragma once
/**
 * @file extraction.hpp
 * @brief Type-safe value extraction from BiDi script evaluation results
 *
 * Provides generic helpers for converting BiDi JSON responses to C++ types
 * with proper error handling and context preservation.
 *
 * These helpers follow the same pattern as function_wrapper.hpp and
 * marshalling.hpp for consistent type-safe operations across the codebase.
 */

#include "bidi/script_eval.hpp"
#include <boost/json.hpp>
#include <boost/json/value_to.hpp>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <typeinfo>

// Forward declarations must be included
namespace bidi::script {
struct ScriptExceptionDetails;
struct ScriptEvalOutcome;
class ScriptEvaluateException;
namespace detail {

template <typename T>
inline constexpr bool borrows_script_result = std::is_pointer_v<T>;

template <typename Char, typename Traits>
inline constexpr bool
    borrows_script_result<std::basic_string_view<Char, Traits>> = true;

template <>
inline constexpr bool borrows_script_result<boost::json::string_view> = true;

template <typename T, std::size_t Extent>
inline constexpr bool borrows_script_result<std::span<T, Extent>> = true;

template <typename T>
inline constexpr bool borrows_script_result<std::reference_wrapper<T>> = true;

template <typename T>
concept MapWithBorrowedKeys = boost::json::is_map_like<T>::value && requires {
    requires borrows_script_result<std::remove_cvref_t<
        std::tuple_element_t<0, std::ranges::range_value_t<T>>>>;
};

struct OwningScriptResult {};

// Boost.JSON propagates the conversion context to member and element values.
// Its map conversion constructs keys directly from the JSON object's keys.
template <typename T>
    requires(borrows_script_result<T> || MapWithBorrowedKeys<T>)
auto tag_invoke(boost::json::value_to_tag<T>, const boost::json::value &,
                const OwningScriptResult &) -> T {
    throw std::runtime_error("Script result fields must own their data");
}

inline auto decode_special_number(const boost::json::value &value) -> double {
    if (value == "NaN") {
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (value == "Infinity") {
        return std::numeric_limits<double>::infinity();
    }
    if (value == "-Infinity") {
        return -std::numeric_limits<double>::infinity();
    }
    if (value == "-0") {
        return -0.0;
    }
    throw std::runtime_error("Invalid script number value");
}

inline auto decode_remote_value(const boost::json::object &remote)
    -> boost::json::value {
    const auto *type = remote.if_contains("type");
    if (type && (*type == "null" || *type == "undefined")) {
        return nullptr;
    }
    const auto &value = remote.at("value");
    if (type && *type == "number" && !value.is_number()) {
        return decode_special_number(value);
    }
    if (type && *type == "array") {
        const auto &items = value.as_array();
        boost::json::array result;
        result.reserve(items.size());
        for (const auto &item : items) {
            result.emplace_back(decode_remote_value(item.as_object()));
        }
        return result;
    }
    if (type && *type == "object") {
        boost::json::object result;
        const auto &properties = value.as_array();
        result.reserve(properties.size());
        for (const auto &property : properties) {
            const auto &pair = property.as_array();
            if (pair.size() != 2) {
                throw std::runtime_error("Invalid script object property");
            }
            const auto &key = pair[0];
            if (!key.is_string() && key.as_object().at("type") != "string") {
                throw std::runtime_error("Invalid script object property name");
            }
            const auto &name = key.is_string()
                                   ? key.as_string()
                                   : key.as_object().at("value").as_string();
            if (!result.emplace(name, decode_remote_value(pair[1].as_object()))
                     .second) {
                throw std::runtime_error("Duplicate script object property");
            }
        }
        return result;
    }
    return boost::json::value(value, boost::json::storage_ptr{});
}

} // namespace detail
} // namespace bidi::script

namespace bidi::script {

/**
 * @brief Extract typed value from BiDi evaluation result
 *
 * Handles the common pattern:
 * {
 *   "type": "...",
 *   "result": {
 *     "type": "...",
 *     "value": <actual_value>
 *   }
 * }
 *
 * @tparam T Owning C++ type for the decoded value, or void to discard it
 * @param result BiDi evaluation result object
 * @return Extracted value converted to type T
 * @throws std::runtime_error if extraction fails
 *
 * JavaScript undefined is represented as JSON null during conversion.
 * BiDi special numbers are represented as C++ floating-point values.
 * Custom conversions must return owned data and forward the conversion
 * context to any nested value_to or try_value_to calls.
 *
 * @example
 * @code
 * boost::json::object result = get_eval_result();
 * auto title = extract_value<std::string>(result);
 * auto count = extract_value<int>(result);
 * @endcode
 */
template <typename T>
[[nodiscard]] auto extract_value(const boost::json::object &result) -> T {
    static_assert(!detail::borrows_script_result<std::remove_cvref_t<T>>,
                  "Use an owning type for a script result");
    try {
        // Navigate to the actual value
        if (!result.contains("result")) {
            throw std::runtime_error(
                "Missing 'result' field in evaluation response");
        }

        const auto &result_obj = result.at("result");
        if (!result_obj.is_object()) {
            throw std::runtime_error("'result' field is not an object");
        }

        if constexpr (!std::is_void_v<T>) {
            return boost::json::value_to<T>(
                detail::decode_remote_value(result_obj.as_object()),
                detail::OwningScriptResult{});
        }
    } catch (const std::exception &e) {
        throw std::runtime_error(std::format(
            "Failed to extract value as {}: {}; Result: {}", typeid(T).name(),
            e.what(), boost::json::serialize(result)));
    }
}

/**
 * @brief Extract optional typed value from BiDi result
 *
 * Returns std::nullopt if value is missing or extraction fails.
 * Useful for optional properties or fallback scenarios.
 *
 * @tparam T Target C++ type
 * @param result BiDi evaluation result object
 * @return std::optional<T> containing value or nullopt
 *
 * @example
 * @code
 * auto maybe_title = extract_value_opt<std::string>(result);
 * if (maybe_title) {
 *     std::cout << "Title: " << *maybe_title << "\n";
 * }
 * @endcode
 */
template <typename T>
[[nodiscard]] auto extract_value_opt(const boost::json::object &result)
    -> std::optional<T> {
    try {
        return extract_value<T>(result);
    } catch (...) {
        return std::nullopt;
    }
}

/**
 * @brief Extract value with fallback
 *
 * @tparam T Target C++ type
 * @param result BiDi evaluation result object
 * @param fallback Default value if extraction fails
 * @return Extracted value or fallback
 *
 * @example
 * @code
 * auto title = extract_value_or(result, std::string("Untitled"));
 * auto count = extract_value_or(result, 0);
 * @endcode
 */
template <typename T>
[[nodiscard]] auto extract_value_or(const boost::json::object &result,
                                    T fallback) -> T {
    return extract_value_opt<T>(result).value_or(std::move(fallback));
}

/**
 * @brief Check if result contains a valid value
 *
 * @param result BiDi evaluation result object
 * @return true if result has extractable value
 *
 * @example
 * @code
 * if (has_value(result)) {
 *     auto val = extract_value<std::string>(result);
 * }
 * @endcode
 */
[[nodiscard]] inline auto has_value(const boost::json::object &result) noexcept
    -> bool {
    const auto *remote = result.if_contains("result");
    const auto *object = remote ? remote->if_object() : nullptr;
    const auto *type = object ? object->if_contains("type") : nullptr;
    return object && (object->contains("value") ||
                      (type && (*type == "null" || *type == "undefined")));
}

// ==================== ScriptEvalOutcome Extraction ====================

// Note: Implementations require script_eval.hpp to be included by the user
// These are forward-declared here to avoid circular dependency

/**
 * @brief Extract typed value from ScriptEvalOutcome
 *
 * Throws ScriptEvaluateException if outcome contains an exception.
 * Otherwise extracts the value with type conversion.
 *
 * @tparam T Target C++ type
 * @param outcome ScriptEvalOutcome from policy-aware evaluation
 * @return Extracted value converted to type T
 * @throws ScriptEvaluateException if outcome has exception
 * @throws std::runtime_error if extraction fails
 *
 * @note Requires including "bidi/script_eval.hpp" before use
 *
 * @example
 * @code
 * #include "bidi/script_eval.hpp"
 * auto outcome = co_await client->evaluate(expr, ctx, return_outcome);
 * auto title = extract_value_from_outcome<std::string>(outcome);
 * @endcode
 */
template <typename T>
[[nodiscard]] auto extract_value_from_outcome(const ScriptEvalOutcome &outcome)
    -> T {
    // Check for script exception first
    if (outcome.has_exception()) {
        throw ScriptEvaluateException(*outcome.exception);
    }

    // Extract from result value
    try {
        if (!outcome.result.is_object()) {
            throw std::runtime_error("Result is not an object");
        }

        return extract_value<T>(outcome.result.as_object());

    } catch (const ScriptEvaluateException &) {
        throw; // Preserve script exceptions
    } catch (const std::exception &e) {
        throw std::runtime_error(
            std::string("Failed to extract value from ScriptEvalOutcome: ") +
            e.what());
    }
}

/**
 * @brief Extract optional typed value from ScriptEvalOutcome
 *
 * Returns nullopt if outcome has exception or extraction fails.
 *
 * @tparam T Target C++ type
 * @param outcome ScriptEvalOutcome from policy-aware evaluation
 * @return std::optional<T> containing value or nullopt
 *
 * @note Requires including "bidi/script_eval.hpp" before use
 */
template <typename T>
[[nodiscard]] auto
extract_value_from_outcome_opt(const ScriptEvalOutcome &outcome)
    -> std::optional<T> {
    try {
        return extract_value_from_outcome<T>(outcome);
    } catch (...) {
        return std::nullopt;
    }
}

/**
 * @brief Extract value from ScriptEvalOutcome with fallback
 *
 * Returns fallback if outcome has exception or extraction fails.
 *
 * @tparam T Target C++ type
 * @param outcome ScriptEvalOutcome from policy-aware evaluation
 * @param fallback Default value
 * @return Extracted value or fallback
 *
 * @note Requires including "bidi/script_eval.hpp" before use
 */
template <typename T>
[[nodiscard]] auto
extract_value_from_outcome_or(const ScriptEvalOutcome &outcome, T fallback)
    -> T {
    return extract_value_from_outcome_opt<T>(outcome).value_or(
        std::move(fallback));
}

} // namespace bidi::script
