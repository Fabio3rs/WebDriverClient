export module webdriverclient.bidi.connection_builder;

import std;
export import webdriverclient.bidi.client;
export import webdriverclient.bidi.guards;
import webdriverclient.thread_pool;

export extern "C++" {
    namespace bidi {

    class ConnectionBuilder {
      public:
        [[nodiscard]] static auto to(std::string_view webdriver_url)
            -> ConnectionBuilder {
            ConnectionBuilder builder;
            builder.webdriver_url_ = std::string(webdriver_url);
            return builder;
        }

        [[nodiscard]] auto with_capabilities(WebDriver::json caps) const
            -> ConnectionBuilder {
            ConnectionBuilder out = *this;
            out.capabilities_ = std::move(caps);
            return out;
        }

        [[nodiscard]] auto
        use_existing_websocket(std::string ws_url,
                               std::string session_id = "") const
            -> ConnectionBuilder {
            ConnectionBuilder out = *this;
            out.existing_websocket_ = std::move(ws_url);
            out.existing_session_id_ = std::move(session_id);
            return out;
        }

        [[nodiscard]] auto with_chrome() const -> ConnectionBuilder {
            ConnectionBuilder out = *this;
            out.browser_type_ = "chrome";
            return out;
        }

        [[nodiscard]] auto headless() const -> ConnectionBuilder {
            ConnectionBuilder out = *this;
            out.headless_ = true;
            return out;
        }

        [[nodiscard]] auto no_sandbox() const -> ConnectionBuilder {
            ConnectionBuilder out = *this;
            out.browser_args_.emplace_back("--no-sandbox");
            return out;
        }

        // Replace the explicit browser arguments and keep the headless setting.
        [[nodiscard]] auto with_args(std::vector<std::string> args) const
            -> ConnectionBuilder {
            ConnectionBuilder out = *this;
            out.browser_args_ = std::move(args);
            return out;
        }

        // Phase 1: HTTP handshake only (blocks, returns webSocketUrl and
        // SessionGuard for lifecycle management)
        [[nodiscard]] auto get_websocket_url()
            && -> std::pair<std::string, std::shared_ptr<SessionGuard>> {
            WebDriver::json args = WebDriver::json::array();
            for (const auto &arg : browser_args_) {
                args.push_back(arg);
            }
            if (headless_ &&
                std::ranges::none_of(browser_args_, is_headless_arg)) {
                args.push_back("--headless");
            }

            if (existing_websocket_.has_value()) {
                return {*existing_websocket_, {}};
            }

            auto session_guard = std::make_shared<SessionGuard>(webdriver_url_);
            std::expected<std::string, std::string> ws;
            if (capabilities_.has_value()) {
                ws = session_guard->connect_with_payload(*capabilities_);
            } else {
                ws = session_guard->connect(args, browser_type_, true);
            }
            if (!ws) {
                throw std::runtime_error("Session connect failed: " +
                                         ws.error());
            }

            return {*ws, session_guard};
        }

        // Start the HTTP and WebSocket handshakes on first consumption.
        // The caller keeps the io_context alive through connection and
        // shutdown.
        [[nodiscard]] auto
        connect(boost::asio::io_context &ioc) && -> Task<Client::Ptr>;

      private:
        static auto is_headless_arg(std::string_view argument) -> bool {
            constexpr std::string_view whitespace = " \t\n\r\f\v";
            const auto first = argument.find_first_not_of(whitespace);
            if (first == std::string_view::npos) {
                return false;
            }
            argument = argument.substr(
                first, argument.find_last_not_of(whitespace) - first + 1);
            if (argument.starts_with("--")) {
                argument.remove_prefix(2);
            }
            return argument.substr(0, argument.find('=')) == "headless";
        }

        std::string webdriver_url_{"http://localhost:9515"};
        std::vector<std::string> browser_args_;
        std::string browser_type_{"chrome"};
        bool headless_{false};
        std::optional<WebDriver::json> capabilities_;
        std::optional<std::string> existing_websocket_;
        std::optional<std::string> existing_session_id_;
    };

    inline auto connect_to(std::string_view url) -> ConnectionBuilder {
        return ConnectionBuilder::to(url);
    }

    } // namespace bidi
}

extern "C++" {
namespace bidi {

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

} // namespace bidi
}
