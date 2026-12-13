/**
 * @file webdriverclient.bidi.commands.log.cppm
 * @brief Log module types for W3C WebDriver BiDi
 *
 * Enums and types for log events
 */

export module webdriverclient.bidi.commands.log;

import std;
export import webdriverclient.deps.boost;

export namespace bidi::commands::log {

/**
 * @brief Spec: log.Level enum
 */
enum class Level { debug, info, warn, error };

} // namespace bidi::commands::log

export namespace bidi::commands {

auto to_string(log::Level level) noexcept -> std::string_view {
    switch (level) {
    case log::Level::debug:
        return "debug";
    case log::Level::info:
        return "info";
    case log::Level::warn:
        return "warn";
    case log::Level::error:
        return "error";
    }
    return "info"; // default
}

} // namespace bidi::commands
