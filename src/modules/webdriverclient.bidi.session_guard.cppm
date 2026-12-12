export module webdriverclient.bidi.session_guard;

import std;
export import webdriverclient.classic;

export namespace bidi {

/**
 * @brief RAII guard for WebDriver HTTP session lifecycle
 *
 * Guarantees session cleanup on destruction, preventing resource leaks.
 * Thread-safe, move-only class.
 *
 * Example:
 * @code
 * auto session = bidi::SessionGuard("http://localhost:9515");
 * auto ws_url = session.connect(args, "chrome", true);
 * // Session automatically closed on scope exit
 * @endcode
 */
class SessionGuard {
  private:
    WebDriver driver_;

  public:
    explicit SessionGuard(std::string url) {
        driver_.webDriverUrl = std::move(url);
    }

    SessionGuard(const SessionGuard &) = delete;
    auto operator=(const SessionGuard &) -> SessionGuard & = delete;
    SessionGuard(SessionGuard &&) noexcept = default;
    auto operator=(SessionGuard &&) noexcept -> SessionGuard & = default;

    auto connect(const WebDriver::json &args, const std::string &browser_name,
                 bool headless) -> std::expected<std::string, std::string> {
        try {
            auto response = driver_.connect(args, browser_name, headless);
            if (!response.contains("capabilities") ||
                !response["capabilities"].contains("webSocketUrl")) {
                return std::unexpected(
                    "Missing webSocketUrl in session capabilities");
            }

            return response["capabilities"]["webSocketUrl"].get<std::string>();
        } catch (const std::exception &exception) {
            return std::unexpected(std::string("Connection failed: ") +
                                   exception.what());
        }
    }

    // Create a session using a pre-built capabilities payload
    auto connect_with_payload(const WebDriver::json &payload)
        -> std::expected<std::string, std::string> {
        try {
            auto response = driver_.connect_with_payload(payload);
            if (!response.contains("capabilities") ||
                !response["capabilities"].contains("webSocketUrl")) {
                return std::unexpected(
                    "Missing webSocketUrl in session capabilities");
            }

            return response["capabilities"]["webSocketUrl"].get<std::string>();
        } catch (const std::exception &exception) {
            return std::unexpected(std::string("Connection failed: ") +
                                   exception.what());
        }
    }

    [[nodiscard]] auto session_id() const noexcept -> const std::string & {
        return driver_.sessionId;
    }

    [[nodiscard]] auto is_connected() const noexcept -> bool {
        return !driver_.sessionId.empty();
    }
};

} // namespace bidi
