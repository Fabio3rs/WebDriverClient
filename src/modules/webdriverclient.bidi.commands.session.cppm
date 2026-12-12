/**
 * @file webdriverclient.bidi.commands.session.cppm
 * @brief Session command builders for W3C WebDriver BiDi
 *
 * Commands for session management: subscribe, unsubscribe, status
 */

export module webdriverclient.bidi.commands.session;

import std;
export import webdriverclient.deps.boost;

export namespace bidi::commands::session {

/**
 * @brief Build session.subscribe params
 * @param events List of event names to subscribe to
 * @param contexts Optional list of browsing context IDs to filter events
 * @return Params object for session.subscribe command
 */
[[nodiscard]] auto subscribe(const std::vector<std::string> &events,
                             const std::vector<std::string> &contexts = {})
    -> boost::json::object;

/**
 * @brief Build session.unsubscribe params
 * @param events List of event names to unsubscribe from
 * @param contexts Optional list of browsing context IDs
 * @return Params object for session.unsubscribe command
 */
[[nodiscard]] auto unsubscribe(const std::vector<std::string> &events,
                               const std::vector<std::string> &contexts = {})
    -> boost::json::object;

/**
 * @brief Build session.status params (empty)
 * @return Params object for session.status command
 */
[[nodiscard]] auto status() -> boost::json::object;

auto subscribe(const std::vector<std::string> &events,
               const std::vector<std::string> &contexts)
    -> boost::json::object {
    boost::json::object params;

    // events is required
    boost::json::array events_array;
    for (const auto &event : events) {
        events_array.emplace_back(event);
    }
    params["events"] = std::move(events_array);

    // contexts is optional
    if (!contexts.empty()) {
        boost::json::array contexts_array;
        for (const auto &context : contexts) {
            contexts_array.emplace_back(context);
        }
        params["contexts"] = std::move(contexts_array);
    }

    return params;
}

auto unsubscribe(const std::vector<std::string> &events,
                 const std::vector<std::string> &contexts)
    -> boost::json::object {
    // Same structure as subscribe
    return subscribe(events, contexts);
}

auto status() -> boost::json::object {
    return boost::json::object{}; // session.status has no parameters
}

} // namespace bidi::commands::session
