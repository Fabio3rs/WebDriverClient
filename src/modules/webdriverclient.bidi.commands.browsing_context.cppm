/**
 * @file webdriverclient.bidi.commands.browsing_context.cppm
 * @brief BrowsingContext command builders for W3C WebDriver BiDi
 *
 * Commands for browsing context management: create, navigate, close, getTree,
 * reload
 */

export module webdriverclient.bidi.commands.browsing_context;

import std;
export import webdriverclient.deps.boost;
export import webdriverclient.bidi.types.browsing_context;

export namespace bidi::commands::browsing_context {

/**
 * @brief Spec: browsingContext.create types
 */
enum class CreateType { tab, window };

/**
 * @brief Spec: browsingContext.navigate wait states
 */
enum class ReadinessState { none, interactive, complete };

/**
 * @brief Build browsingContext.create params
 * @param type Type of browsing context to create (tab or window)
 * @param reference_context Optional reference context ID
 * @return Params object for browsingContext.create command
 */
[[nodiscard]] auto create(CreateType type,
                          std::string_view reference_context = {})
    -> boost::json::object;

/**
 * @brief Build browsingContext.navigate params
 * @param context Browsing context ID
 * @param url URL to navigate to
 * @param wait Readiness state to wait for
 * @return Params object for browsingContext.navigate command
 */
[[nodiscard]] auto navigate(std::string_view context, std::string_view url,
                            ReadinessState wait = ReadinessState::complete)
    -> boost::json::object;

/**
 * @brief Build browsingContext.close params
 * @param context Browsing context ID to close
 * @return Params object for browsingContext.close command
 */
[[nodiscard]] auto close(std::string_view context) -> boost::json::object;

/**
 * @brief Build browsingContext.getTree params
 * @param root Optional root context ID
 * @param max_depth Maximum depth to traverse (-1 for unlimited)
 * @return Params object for browsingContext.getTree command
 */
[[nodiscard]] auto get_tree(std::string_view root = {}, int max_depth = -1)
    -> boost::json::object;

/**
 * @brief Build browsingContext.reload params
 * @param context Browsing context ID to reload
 * @param ignore_cache Whether to ignore cache
 * @param wait Readiness state to wait for
 * @return Params object for browsingContext.reload command
 */
[[nodiscard]] auto reload(std::string_view context, bool ignore_cache = false,
                          ReadinessState wait = ReadinessState::complete)
    -> boost::json::object;

/**
 * @brief Build browsingContext.activate params
 * @param context Browsing context ID to activate and focus
 * @return Params object for browsingContext.activate command
 * @see https://w3c.github.io/webdriver-bidi/#command-browsingContext-activate
 */
[[nodiscard]] auto activate(std::string_view context) -> boost::json::object;

/**
 * @brief Build browsingContext.handleUserPrompt params
 * @param context Browsing context ID
 * @param accept Whether to accept the prompt (default: true)
 * @param user_text Text to provide for prompt dialogs (default: empty)
 * @return Params object for browsingContext.handleUserPrompt command
 * @see
 * https://w3c.github.io/webdriver-bidi/#command-browsingContext-handleUserPrompt
 */
[[nodiscard]] auto
handle_user_prompt(std::string_view context,
                   std::optional<bool> accept = std::nullopt,
                   std::optional<std::string_view> user_text = std::nullopt)
    -> boost::json::object;

/**
 * @brief Build browsingContext.locateNodes params
 * @param context Browsing context ID
 * @param locator Locator variant (CSS, XPath, Accessibility, InnerText,
 * Context)
 * @param max_node_count Optional maximum number of nodes to return
 * @param sandbox Optional sandbox name for isolation
 * @param start_nodes Optional list of start node references (SharedReference
 * IDs)
 * @return Params object for browsingContext.locateNodes command
 * @see
 * https://w3c.github.io/webdriver-bidi/#command-browsingContext-locateNodes
 */
[[nodiscard]] auto
locate_nodes(std::string_view context,
             const types::browsing_context::Locator &locator,
             std::optional<std::uint64_t> max_node_count = std::nullopt,
             std::optional<std::string_view> sandbox = std::nullopt,
             std::optional<std::vector<std::string>> start_nodes = std::nullopt)
    -> boost::json::object;

/**
 * @brief Build browsingContext.captureScreenshot params
 * @param context Browsing context ID
 * @param origin Screenshot origin: "viewport" or "document" (default:
 * "viewport")
 * @param format Image format specification (type + optional quality)
 * @param clip Clip rectangle (ElementClipRectangle | BoxClipRectangle)
 * @return Params object for browsingContext.captureScreenshot command
 * @see
 * https://w3c.github.io/webdriver-bidi/#command-browsingContext-captureScreenshot
 */
[[nodiscard]] auto capture_screenshot(
    std::string_view context,
    std::optional<std::string_view> origin = std::nullopt,
    std::optional<types::browsing_context::ImageFormat> format = std::nullopt,
    std::optional<types::browsing_context::ClipRectangle> clip = std::nullopt)
    -> boost::json::object;

} // namespace bidi::commands::browsing_context

export namespace bidi::commands {

auto to_string(browsing_context::CreateType type) noexcept -> std::string_view {
    switch (type) {
    case browsing_context::CreateType::tab:
        return "tab";
    case browsing_context::CreateType::window:
        return "window";
    }
    return "window"; // default
}

auto to_string(browsing_context::ReadinessState state) noexcept
    -> std::string_view {
    switch (state) {
    case browsing_context::ReadinessState::none:
        return "none";
    case browsing_context::ReadinessState::interactive:
        return "interactive";
    case browsing_context::ReadinessState::complete:
        return "complete";
    }
    return "complete"; // default
}

} // namespace bidi::commands

export namespace bidi::commands::browsing_context {

auto create(CreateType type, std::string_view reference_context)
    -> boost::json::object {
    boost::json::object params;
    params["type"] = to_string(type);

    if (!reference_context.empty()) {
        params["referenceContext"] = reference_context;
    }

    return params;
}

auto navigate(std::string_view context, std::string_view url,
              ReadinessState wait) -> boost::json::object {
    boost::json::object params;
    params["context"] = context;
    params["url"] = url;
    params["wait"] = to_string(wait);
    return params;
}

auto close(std::string_view context) -> boost::json::object {
    boost::json::object params;
    params["context"] = context;
    return params;
}

auto get_tree(std::string_view root, int max_depth) -> boost::json::object {
    boost::json::object params;

    if (!root.empty()) {
        params["root"] = root;
    }

    if (max_depth >= 0) {
        params["maxDepth"] = max_depth;
    }

    return params;
}

auto reload(std::string_view context, bool ignore_cache, ReadinessState wait)
    -> boost::json::object {
    boost::json::object params;
    params["context"] = context;
    params["ignoreCache"] = ignore_cache;
    params["wait"] = to_string(wait);
    return params;
}

auto activate(std::string_view context) -> boost::json::object {
    boost::json::object params;
    params["context"] = context;
    return params;
}

auto handle_user_prompt(std::string_view context, std::optional<bool> accept,
                        std::optional<std::string_view> user_text)
    -> boost::json::object {
    boost::json::object params;
    params["context"] = context;

    if (accept.has_value()) {
        params["accept"] = *accept;
    }

    if (user_text.has_value()) {
        params["userText"] = *user_text;
    }

    return params;
}

auto locate_nodes(std::string_view context,
                  const types::browsing_context::Locator &locator,
                  std::optional<std::uint64_t> max_node_count,
                  std::optional<std::string_view> sandbox,
                  std::optional<std::vector<std::string>> start_nodes)
    -> boost::json::object {
    boost::json::object params;
    params["context"] = context;

    // Serialize locator using Boost.JSON tag_invoke
    params["locator"] = boost::json::value_from(locator);

    if (max_node_count.has_value()) {
        params["maxNodeCount"] = *max_node_count;
    }

    if (sandbox.has_value() && !sandbox->empty()) {
        params["sandbox"] = *sandbox;
    }

    if (start_nodes.has_value() && !start_nodes->empty()) {
        boost::json::array start_nodes_array;
        for (const auto &node : *start_nodes) {
            boost::json::object shared_ref;
            shared_ref["sharedId"] = node;
            start_nodes_array.emplace_back(std::move(shared_ref));
        }
        params["startNodes"] = std::move(start_nodes_array);
    }

    return params;
}

auto capture_screenshot(
    std::string_view context, std::optional<std::string_view> origin,
    std::optional<types::browsing_context::ImageFormat> format,
    std::optional<types::browsing_context::ClipRectangle> clip)
    -> boost::json::object {
    boost::json::object params;
    params["context"] = context;

    if (origin.has_value() && !origin->empty()) {
        params["origin"] = *origin;
    }

    if (format.has_value()) {
        params["format"] = boost::json::value_from(*format);
    }

    if (clip.has_value()) {
        params["clip"] = boost::json::value_from(*clip);
    }

    return params;
}

} // namespace bidi::commands::browsing_context
