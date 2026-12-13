/**
 * @file webdriverclient.bidi.commands.util.cppm
 * @brief Utility functions for command module types
 *
 * Enum to string converters and LocalValue builders
 */

export module webdriverclient.bidi.commands.util;

import std;
export import webdriverclient.deps.boost;
export import webdriverclient.bidi.commands.browsing_context;
export import webdriverclient.bidi.commands.log;
export import webdriverclient.bidi.commands.script;

export namespace bidi::commands {

// ======================== LocalValue Builders ========================

/**
 * @brief Create BiDi LocalValue from string
 */
[[nodiscard]] auto local_value_string(std::string_view value)
    -> boost::json::object;

/**
 * @brief Create BiDi LocalValue from number
 */
[[nodiscard]] auto local_value_number(double value) -> boost::json::object;

/**
 * @brief Create BiDi LocalValue from boolean
 */
[[nodiscard]] auto local_value_boolean(bool value) -> boost::json::object;

/**
 * @brief Create BiDi LocalValue for null
 */
[[nodiscard]] auto local_value_null() -> boost::json::object;

auto local_value_string(std::string_view value) -> boost::json::object {
    return boost::json::object{{"type", "string"}, {"value", value}};
}

auto local_value_number(double value) -> boost::json::object {
    std::string_view special;
    if (std::isnan(value)) {
        special = "NaN";
    } else if (std::isinf(value)) {
        special = std::signbit(value) ? "-Infinity" : "Infinity";
    } else if (value == 0.0 && std::signbit(value)) {
        special = "-0";
    }
    if (!special.empty()) {
        return {{"type", "number"}, {"value", special}};
    }
    return boost::json::object{{"type", "number"}, {"value", value}};
}

auto local_value_boolean(bool value) -> boost::json::object {
    return boost::json::object{{"type", "boolean"}, {"value", value}};
}

auto local_value_null() -> boost::json::object {
    return boost::json::object{{"type", "null"}};
}

} // namespace bidi::commands
