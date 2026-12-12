module;

#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <boost/url/parse.hpp>
#if __has_include(<boost/outcome.hpp>)
#include <boost/outcome.hpp>
#endif

export module webdriverclient.deps.boost;

// Export the declarations used by WebDriverClient while preserving Boost's
// original linkage and the CMake targets that provide its compiled libraries.

// Asio specializes coroutine_traits for its awaitable type.
export namespace std {
using ::std::coroutine_traits;
}

export namespace boost::asio {
using ::boost::asio::operator!;
using ::boost::asio::operator&;
using ::boost::asio::operator|;
using ::boost::asio::operator~;
using ::boost::asio::any_io_executor;
using ::boost::asio::async_initiate;
using ::boost::asio::awaitable;
using ::boost::asio::bind_allocator;
using ::boost::asio::bind_cancellation_slot;
using ::boost::asio::bind_executor;
using ::boost::asio::buffer;
using ::boost::asio::cancellation_signal;
using ::boost::asio::cancellation_slot;
using ::boost::asio::cancellation_type;
using ::boost::asio::co_spawn;
using ::boost::asio::completion_token_for;
using ::boost::asio::const_buffer;
using ::boost::asio::detached_t;
using ::boost::asio::disable_cancellation;
using ::boost::asio::dispatch;
using ::boost::asio::executor_binder;
using ::boost::asio::executor_work_guard;
using ::boost::asio::get_associated_allocator;
using ::boost::asio::get_associated_cancellation_slot;
using ::boost::asio::get_associated_executor;
using ::boost::asio::io_context;
using ::boost::asio::make_strand;
using ::boost::asio::make_work_guard;
using ::boost::asio::post;
using ::boost::asio::redirect_error;
using ::boost::asio::socket_base;
using ::boost::asio::steady_timer;
using ::boost::asio::strand;
using ::boost::asio::system_executor;
using ::boost::asio::thread_pool;
using ::boost::asio::use_awaitable_t;
using ::boost::asio::use_future_t;
} // namespace boost::asio

// Beast's TCP stream declares the SSL stream template as a friend.
export namespace boost::asio::ssl {
using ::boost::asio::ssl::stream;
}

export namespace boost::asio::error {
using ::boost::asio::error::already_started;
using ::boost::asio::error::broken_pipe;
using ::boost::asio::error::connection_reset;
using ::boost::asio::error::eof;
using ::boost::asio::error::invalid_argument;
using ::boost::asio::error::make_error_code;
using ::boost::asio::error::not_connected;
using ::boost::asio::error::operation_aborted;
using ::boost::asio::error::timed_out;
using ::boost::asio::error::would_block;
} // namespace boost::asio::error

export namespace boost::asio::ip {
using ::boost::asio::ip::address_v4;
using ::boost::asio::ip::address_v6;
using ::boost::asio::ip::tcp;
} // namespace boost::asio::ip

export namespace boost::asio::this_coro {
using ::boost::asio::this_coro::cancellation_state_t;
using ::boost::asio::this_coro::executor_t;
using ::boost::asio::this_coro::reset_cancellation_state;
} // namespace boost::asio::this_coro

export namespace boost::beast {
using ::boost::beast::async_teardown;
using ::boost::beast::beast_close_socket;
using ::boost::beast::buffers_to_string;
using ::boost::beast::flat_buffer;
using ::boost::beast::get_lowest_layer;
using ::boost::beast::role_type;
using ::boost::beast::string_view;
using ::boost::beast::tcp_stream;
using ::boost::beast::teardown;
} // namespace boost::beast

export namespace boost::beast::http {
using ::boost::beast::http::async_read;
using ::boost::beast::http::async_write;
using ::boost::beast::http::empty_body;
using ::boost::beast::http::field;
using ::boost::beast::http::request;
using ::boost::beast::http::response;
using ::boost::beast::http::status;
} // namespace boost::beast::http

export namespace boost::beast::websocket {
using ::boost::beast::websocket::async_teardown;
using ::boost::beast::websocket::close_code;
using ::boost::beast::websocket::error;
using ::boost::beast::websocket::frame_type;
using ::boost::beast::websocket::is_upgrade;
using ::boost::beast::websocket::request_type;
using ::boost::beast::websocket::stream;
using ::boost::beast::websocket::stream_base;
} // namespace boost::beast::websocket

export namespace boost::system {
using ::boost::system::error_code;
using ::boost::system::system_error;
} // namespace boost::system

export namespace boost::system::errc {
using ::boost::system::errc::errc_t;
using ::boost::system::errc::invalid_argument;
using ::boost::system::errc::io_error;
using ::boost::system::errc::make_error_code;
using ::boost::system::errc::operation_canceled;
using ::boost::system::errc::permission_denied;
using ::boost::system::errc::protocol_error;
using ::boost::system::errc::protocol_not_supported;
using ::boost::system::errc::timed_out;
} // namespace boost::system::errc

export namespace boost::json {
using ::boost::json::operator==;
using ::boost::json::operator!=;
using ::boost::json::operator<<;
using ::boost::json::array;
using ::boost::json::is_map_like;
using ::boost::json::kind;
using ::boost::json::monotonic_resource;
using ::boost::json::object;
using ::boost::json::parse;
using ::boost::json::serialize;
using ::boost::json::storage_ptr;
using ::boost::json::string;
using ::boost::json::string_view;
using ::boost::json::to_string;
using ::boost::json::try_value_to_tag;
using ::boost::json::value;
using ::boost::json::value_from;
using ::boost::json::value_from_tag;
using ::boost::json::value_to;
using ::boost::json::value_to_tag;
} // namespace boost::json

export namespace boost::urls {
using ::boost::urls::parse_uri;
using ::boost::urls::scheme;
} // namespace boost::urls

#if __has_include(<boost/outcome.hpp>)

export namespace boost::outcome_v2 {
using ::boost::outcome_v2::failure;
using ::boost::outcome_v2::result;
using ::boost::outcome_v2::success;
} // namespace boost::outcome_v2
#endif
