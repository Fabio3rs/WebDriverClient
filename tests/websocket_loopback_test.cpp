import webdriverclient.bidi.client;
import webdriverclient.bidi.core;

import webdriverclient.deps.boost;
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <exception>
#include <string>

namespace bidi::core {
namespace {

using net::ip::tcp;
using namespace std::chrono_literals;
using Messages = std::array<std::string, 2>;
using Error = boost::system::error_code;

auto loopback_url(const tcp::acceptor &acceptor) -> std::string {
    return "ws://127.0.0.1:" +
           std::to_string(acceptor.local_endpoint().port()) + "/";
}

auto receive_messages(tcp::acceptor &acceptor, Messages &messages)
    -> net::awaitable<void> {
    ws::stream<tcp::socket> peer(
        co_await acceptor.async_accept(net::use_awaitable_t<>{}));
    co_await peer.async_accept(net::use_awaitable_t<>{});

    beast::flat_buffer buffer;
    for (auto &message : messages) {
        co_await peer.async_read(buffer, net::use_awaitable_t<>{});
        message = beast::buffers_to_string(buffer.data());
        buffer.consume(buffer.size());
    }
    co_await peer.async_close(ws::close_code::normal, net::use_awaitable_t<>{});
}

TEST(WebSocketLoopback, DeliversQueuedMessagesInOrder) {
    net::io_context ioc;
    tcp::acceptor acceptor(ioc,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    auto client = std::make_shared<WebSocketClient>(ioc);
    const Messages sent{std::string(256 * 1024, 'a'),
                        std::string(128 * 1024, 'b')};
    Messages received;
    std::exception_ptr peer_error;
    bool peer_done = false;
    int completions = 0;

    net::co_spawn(ioc, receive_messages(acceptor, received),
                  [&](std::exception_ptr error) {
                      peer_error = error;
                      peer_done = true;
                  });

    client->async_connect(
        loopback_url(acceptor), [&](boost::system::error_code ec) {
            ASSERT_FALSE(ec) << ec.message();
            for (const auto &message : sent) {
                client->async_send(
                    message, [&](boost::system::error_code write_ec) {
                        EXPECT_FALSE(write_ec) << write_ec.message();
                        ++completions;
                    });
            }
        });

    ioc.run_for(5s);
    EXPECT_TRUE(peer_done);
    if (peer_error) {
        EXPECT_NO_THROW(std::rethrow_exception(peer_error));
    }
    EXPECT_EQ(completions, 2);
    EXPECT_TRUE(received == sent);
}

auto wait_for_peer_close(tcp::acceptor &acceptor) -> net::awaitable<void> {
    ws::stream<tcp::socket> peer(
        co_await acceptor.async_accept(net::use_awaitable_t<>{}));
    co_await peer.async_accept(net::use_awaitable_t<>{});

    beast::flat_buffer buffer;
    Error ec;
    co_await peer.async_read(buffer,
                             net::redirect_error(net::use_awaitable_t<>{}, ec));
    EXPECT_EQ(ec, ws::error::closed);
}

TEST(WebSocketLoopback, ConcurrentCloseCompletesDuringRead) {
    net::io_context ioc;
    tcp::acceptor acceptor(ioc,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    WebSocketClient client(ioc);
    int closes = 0;
    int rejected = 0;
    bool peer_done = false;

    net::co_spawn(ioc, wait_for_peer_close(acceptor),
                  [&](std::exception_ptr error) {
                      if (error) {
                          EXPECT_NO_THROW(std::rethrow_exception(error));
                      }
                      peer_done = true;
                  });
    client.async_connect(loopback_url(acceptor), [&](Error ec) {
        ASSERT_FALSE(ec) << ec.message();
        auto closed = [&](Error close_ec) {
            EXPECT_FALSE(close_ec) << close_ec.message();
            ++closes;
        };
        client.start_read_loop();
        client.async_close(closed);
        client.async_close(closed);
        client.async_send("after close", [&](Error write_ec) {
            EXPECT_EQ(write_ec, net::error::operation_aborted);
            ++rejected;
        });
    });

    ioc.run_for(5s);
    EXPECT_TRUE(peer_done);
    EXPECT_EQ(closes, 2);
    EXPECT_EQ(rejected, 1);
}

auto reply_to_session_command(tcp::acceptor &acceptor) -> net::awaitable<void> {
    ws::stream<tcp::socket> peer(
        co_await acceptor.async_accept(net::use_awaitable_t<>{}));
    co_await peer.async_accept(net::use_awaitable_t<>{});
    beast::flat_buffer buffer;
    co_await peer.async_read(buffer, net::use_awaitable_t<>{});
    const auto command =
        boost::json::parse(beast::buffers_to_string(buffer.data()));
    EXPECT_EQ(command.at("method"), "test.owner");
    const auto reply = boost::json::serialize(
        boost::json::object{{"type", "success"},
                            {"id", command.at("id")},
                            {"result", boost::json::object{{"owner", true}}}});
    co_await peer.async_write(net::buffer(reply), net::use_awaitable_t<>{});
    buffer.consume(buffer.size());
    Error ec;
    co_await peer.async_read(buffer,
                             net::redirect_error(net::use_awaitable_t<>{}, ec));
    EXPECT_EQ(ec, ws::error::closed);
}

TEST(WebSocketLoopback, RejectedSessionCannotReplaceOrCloseTheTransportOwner) {
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    auto websocket = std::make_shared<WebSocketClient>(io);
    auto owner = std::make_shared<BiDiSession>(websocket);
    auto other = std::make_shared<BiDiSession>(websocket);
    bool peer_done = false;
    bool owner_replied = false;
    bool rejected_command = false;
    bool owner_closed = false;
    int rejected_starts = 0;

    net::co_spawn(io, reply_to_session_command(acceptor),
                  [&](std::exception_ptr failure) {
                      EXPECT_FALSE(failure);
                      peer_done = true;
                  });

    const auto url = loopback_url(acceptor);
    owner->async_start(url, [&](Error ec) {
        ASSERT_FALSE(ec) << ec.message();
        other->async_start(url, [&](Error error) {
            EXPECT_EQ(error, net::error::already_started);
            ++rejected_starts;
            other->send_command(
                "test.other", {},
                [&](ParsedResponse response) {
                    EXPECT_EQ(response.error_code_raw, "transport");
                    rejected_command = true;
                    other->async_disconnect([&](Error closed) {
                        EXPECT_FALSE(closed) << closed.message();
                        owner->send_command(
                            "test.owner", {},
                            [&](ParsedResponse reply) {
                                EXPECT_TRUE(reply.is_success);
                                const auto *value =
                                    reply.result.if_contains("owner");
                                ASSERT_TRUE(value);
                                EXPECT_EQ(*value, true);
                                owner_replied = true;
                                owner->async_disconnect([&](Error result) {
                                    EXPECT_FALSE(result) << result.message();
                                    owner_closed = true;
                                });
                            },
                            500ms);
                    });
                },
                500ms);
        });
    });
    other->async_start(url, [&](Error ec) {
        EXPECT_EQ(ec, net::error::already_started);
        ++rejected_starts;
    });

    io.run_for(3s);
    EXPECT_EQ(rejected_starts, 2);
    EXPECT_TRUE(rejected_command);
    EXPECT_TRUE(owner_replied);
    EXPECT_TRUE(owner_closed);
    EXPECT_TRUE(peer_done);
}

auto hold_peer(tcp::acceptor &acceptor, net::steady_timer &hold)
    -> net::awaitable<void> {
    auto socket = co_await acceptor.async_accept(net::use_awaitable_t<>{});
    socket.set_option(net::socket_base::receive_buffer_size(4096));
    ws::stream<tcp::socket> peer(std::move(socket));
    co_await peer.async_accept(net::use_awaitable_t<>{});

    Error ec;
    co_await hold.async_wait(net::redirect_error(net::use_awaitable_t<>{}, ec));
}

TEST(WebSocketLoopback, CloseDeadlineCompletesActiveAndQueuedWrites) {
    net::io_context ioc;
    tcp::acceptor acceptor(ioc,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    WebSocketClient client(ioc);
    net::steady_timer hold(ioc, 5s);
    int active_writes = 0;
    int queued_writes = 0;
    int closes = 0;

    net::co_spawn(ioc, hold_peer(acceptor, hold), [](std::exception_ptr error) {
        if (error) {
            EXPECT_NO_THROW(std::rethrow_exception(error));
        }
    });
    client.async_connect(loopback_url(acceptor), [&](Error ec) {
        ASSERT_FALSE(ec) << ec.message();
        client.async_send(std::string(16 * 1024 * 1024, 'x'),
                          [&](Error write_ec) {
                              EXPECT_TRUE(write_ec);
                              ++active_writes;
                          });
        client.async_send("queued", [&](Error write_ec) {
            EXPECT_EQ(write_ec, net::error::operation_aborted);
            ++queued_writes;
        });
        auto closed = [&](Error close_ec) {
            EXPECT_EQ(close_ec, net::error::timed_out);
            EXPECT_EQ(active_writes, 1);
            EXPECT_EQ(queued_writes, 1);
            ++closes;
            hold.cancel();
        };
        client.async_close(closed);
        client.async_close(closed);
    });

    ioc.run_for(6s);
    EXPECT_EQ(closes, 2);
    EXPECT_EQ(active_writes, 1);
    EXPECT_EQ(queued_writes, 1);
}

auto receive_commands_after_write(tcp::acceptor &acceptor,
                                  asyncx::Async<void> release,
                                  std::vector<std::string> &methods)
    -> net::awaitable<void> {
    ws::stream<tcp::socket> peer(
        co_await acceptor.async_accept(net::use_awaitable_t<>{}));
    peer.read_message_max(32 * 1024 * 1024);
    co_await peer.async_accept(net::use_awaitable_t<>{});
    co_await release();

    beast::flat_buffer buffer;
    EXPECT_EQ(co_await peer.async_read(buffer, net::use_awaitable_t<>{}),
              16U * 1024U * 1024U);
    buffer.consume(buffer.size());
    do {
        co_await peer.async_read(buffer, net::use_awaitable_t<>{});
        auto command =
            boost::json::parse(beast::buffers_to_string(buffer.data()));
        buffer.consume(buffer.size());
        methods.emplace_back(command.at("method").as_string());
    } while (methods.back() != "test.afterQueue");
    co_await peer.async_close(ws::close_code::normal, net::use_awaitable_t<>{});
}

TEST(WebSocketLoopback, DropsCommandsThatEndBeforeTheirWriteStarts) {
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    auto websocket = std::make_shared<WebSocketClient>(io);
    auto session = std::make_shared<BiDiSession>(websocket);
    auto release = asyncx::Async<void>::make(io.get_executor());
    std::stop_source stop;
    std::vector<std::string> methods;
    int ended = 0;
    bool blocker_written = false;
    bool peer_done = false;

    net::co_spawn(io, receive_commands_after_write(acceptor, release, methods),
                  [&](std::exception_ptr error) {
                      EXPECT_FALSE(error);
                      peer_done = true;
                  });
    session->async_start(loopback_url(acceptor), [&](Error ec) {
        ASSERT_FALSE(ec) << ec.message();
        websocket->async_send(std::string(16 * 1024 * 1024, 'x'),
                              [&](Error write_ec) {
                                  EXPECT_FALSE(write_ec);
                                  blocker_written = true;
                              });
        auto on_end = [&](std::string_view code, ParsedResponse result) {
            EXPECT_EQ(result.error_code_raw, code);
            EXPECT_FALSE(blocker_written);
            if (++ended == 2) {
                session->send_command("test.afterQueue", {}, {}, 5s);
                release.fulfill();
            }
        };
        session->send_command(
            "test.cancelled", {},
            [on_end](ParsedResponse result) {
                on_end("cancelled", std::move(result));
            },
            5s, std::source_location::current(), stop.get_token());
        session->send_command(
            "test.timedOut", {},
            [on_end](ParsedResponse result) {
                on_end("timeout", std::move(result));
            },
            25ms);
        net::post(session->get_executor(), [&] {
            net::post(session->get_executor(), [&] { stop.request_stop(); });
        });
    });

    io.run_for(6s);
    EXPECT_TRUE(peer_done);
    EXPECT_TRUE(blocker_written);
    EXPECT_EQ(ended, 2);
    EXPECT_EQ(methods, std::vector<std::string>{"test.afterQueue"});
}

TEST(WebSocketLoopback, OwnerDestructionClosesWithReadPending) {
    net::io_context ioc;
    tcp::acceptor acceptor(ioc,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    auto client = std::make_unique<WebSocketClient>(ioc);
    bool peer_done = false;

    net::co_spawn(ioc, wait_for_peer_close(acceptor),
                  [&](std::exception_ptr error) {
                      if (error) {
                          EXPECT_NO_THROW(std::rethrow_exception(error));
                      }
                      peer_done = true;
                  });
    client->async_connect(loopback_url(acceptor), [&](Error ec) {
        ASSERT_FALSE(ec) << ec.message();
        client.reset();
    });

    ioc.run_for(5s);
    EXPECT_TRUE(peer_done);
    EXPECT_TRUE(ioc.stopped());
}

auto send_fragments(tcp::acceptor &acceptor) -> net::awaitable<void> {
    ws::stream<tcp::socket> peer(
        co_await acceptor.async_accept(net::use_awaitable_t<>{}));
    co_await peer.async_accept(net::use_awaitable_t<>{});

    for (auto message :
         {std::string_view("fragment"), std::string_view("ed")}) {
        co_await peer.async_write_some(message == "ed", net::buffer(message),
                                       net::use_awaitable_t<>{});
    }

    std::string chunk(1024 * 1024, 'x');
    Error ec;
    for (int fragment = 0; fragment < 11 && !ec; ++fragment) {
        co_await peer.async_write_some(
            fragment == 10, net::buffer(chunk),
            net::redirect_error(net::use_awaitable_t<>{}, ec));
    }
    if (!ec) {
        beast::flat_buffer buffer;
        co_await peer.async_read(
            buffer, net::redirect_error(net::use_awaitable_t<>{}, ec));
        EXPECT_TRUE(ec == ws::error::closed || ec == net::error::broken_pipe ||
                    ec == net::error::connection_reset)
            << ec.message();
        if (ec == ws::error::closed) {
            EXPECT_EQ(peer.reason().code, ws::close_code::too_big);
        }
    }
}

TEST(WebSocketLoopback, DeliversFragmentedMessageAndRejectsOversizeAssembly) {
    net::io_context ioc;
    tcp::acceptor acceptor(ioc,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    WebSocketClient client(ioc);
    std::vector<std::string> delivered;
    std::vector<Error> errors;
    bool peer_done = false;

    net::co_spawn(ioc, send_fragments(acceptor), [&](std::exception_ptr error) {
        if (error) {
            EXPECT_NO_THROW(std::rethrow_exception(error));
        }
        peer_done = true;
    });
    client.set_message_handler(
        [&](std::string message) { delivered.push_back(std::move(message)); });
    client.set_error_handler([&](Error ec) { errors.push_back(ec); });
    client.async_connect(loopback_url(acceptor),
                         [](Error ec) { EXPECT_FALSE(ec) << ec.message(); });

    ioc.run_for(5s);
    EXPECT_TRUE(peer_done);
    EXPECT_EQ(delivered, std::vector<std::string>{"fragmented"});
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front(), ws::error::message_too_big);
}

auto stop_context_at_close_frame(tcp::acceptor &acceptor, net::io_context &ioc,
                                 bool &received_close) -> net::awaitable<void> {
    ws::stream<tcp::socket> peer(
        co_await acceptor.async_accept(net::use_awaitable_t<>{}));
    peer.control_callback([&](ws::frame_type type, beast::string_view) {
        if (type == ws::frame_type::close) {
            received_close = true;
            ioc.stop();
        }
    });
    co_await peer.async_accept(net::use_awaitable_t<>{});
    beast::flat_buffer buffer;
    Error ec;
    co_await peer.async_read(buffer,
                             net::redirect_error(net::use_awaitable_t<>{}, ec));
}

TEST(WebSocketLoopback, ExecutorDestructionReleasesInterruptedHandshake) {
    net::io_context ioc;
    tcp::acceptor acceptor(ioc,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    WebSocketClient client(ioc);
    bool received_close = false;
    bool close_completed = false;

    net::co_spawn(ioc,
                  stop_context_at_close_frame(acceptor, ioc, received_close),
                  net::detached_t{});
    client.async_connect(loopback_url(acceptor), [&](Error ec) {
        ASSERT_FALSE(ec) << ec.message();
        client.async_close([&](Error) { close_completed = true; });
    });

    ioc.run_for(5s);
    EXPECT_TRUE(received_close);
    EXPECT_FALSE(close_completed);
}

auto stall_upgrade(tcp::acceptor &acceptor, std::function<void()> cancel,
                   bool &peer_closed) -> net::awaitable<void> {
    auto socket = co_await acceptor.async_accept(net::use_awaitable_t<>{});
    beast::flat_buffer buffer;
    beast::http::request<beast::http::empty_body> handshake;
    co_await beast::http::async_read(socket, buffer, handshake,
                                     net::use_awaitable_t<>{});
    EXPECT_TRUE(ws::is_upgrade(handshake));
    cancel();
    std::array<char, 1> unused{};
    Error ec;
    co_await socket.async_read_some(
        net::buffer(unused), net::redirect_error(net::use_awaitable_t<>{}, ec));
    peer_closed = ec == net::error::eof || ec == net::error::connection_reset;
}

TEST(WebSocketLoopback, ClientStopAbortsAnInFlightUpgrade) {
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    auto connection = Client::connect(io, loopback_url(acceptor));
    bool peer_closed = false;
    net::co_spawn(
        io,
        stall_upgrade(
            acceptor, [&] { connection.request_stop(); }, peer_closed),
        [](std::exception_ptr error) { EXPECT_FALSE(error); });
    auto future = connection.as_boost_future();
    io.run_for(2s);

    EXPECT_TRUE(peer_closed);
    ASSERT_EQ(future.wait_for(0s), std::future_status::ready);
    try {
        (void)future.get();
        ADD_FAILURE() << "Expected the WebSocket upgrade to be cancelled";
    } catch (const boost::system::system_error &error) {
        EXPECT_EQ(error.code(), net::error::operation_aborted);
    }
}

TEST(WebSocketLoopback, OpenDeadlineClosesAStalledUpgrade) {
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    WebSocketClient client(io, 250ms);
    bool saw_upgrade = false;
    bool peer_closed = false;
    std::vector<Error> connects;
    std::vector<Error> closes;
    net::co_spawn(io,
                  stall_upgrade(
                      acceptor, [&] { saw_upgrade = true; }, peer_closed),
                  [](std::exception_ptr error) { EXPECT_FALSE(error); });

    client.async_connect(loopback_url(acceptor), [&](Error error) {
        connects.push_back(error);
        client.async_close([&](Error closed) { closes.push_back(closed); });
    });
    io.run_for(2s);

    EXPECT_TRUE(saw_upgrade);
    EXPECT_TRUE(peer_closed);
    EXPECT_EQ(connects, std::vector<Error>{net::error::timed_out});
    EXPECT_EQ(closes, std::vector<Error>{Error{}});
    EXPECT_TRUE(io.stopped());
}

TEST(WebSocketLoopback, ExpiredOpenDeadlineDoesNotStartTcp) {
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    WebSocketClient client(io, 0ms);
    std::vector<Error> connects;
    client.async_connect(loopback_url(acceptor),
                         [&](Error error) { connects.push_back(error); });
    io.run_for(1s);

    EXPECT_EQ(connects, std::vector<Error>{net::error::timed_out});
    EXPECT_TRUE(io.stopped());
    acceptor.non_blocking(true);
    Error error;
    auto peer = acceptor.accept(error);
    EXPECT_EQ(error, net::error::would_block);
}

TEST(WebSocketLoopback, AssociatedCancellationSlotAbortsAnInFlightUpgrade) {
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    net::cancellation_signal stop;
    WebSocketClient client(io);
    bool peer_closed = false;
    std::optional<Error> completion;
    net::co_spawn(io,
                  stall_upgrade(
                      acceptor,
                      [&] { stop.emit(net::cancellation_type::terminal); },
                      peer_closed),
                  [](std::exception_ptr error) { EXPECT_FALSE(error); });
    client.async_connect(
        loopback_url(acceptor),
        net::bind_cancellation_slot(stop.slot(),
                                    [&](Error error) { completion = error; }));
    io.run_for(2s);

    EXPECT_TRUE(peer_closed);
    EXPECT_EQ(completion, net::error::operation_aborted);
}

TEST(WebSocketLoopback,
     SessionStartRecordsCancellationBeforeTransportInitiation) {
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    net::cancellation_signal stop;
    auto session =
        std::make_shared<BiDiSession>(std::make_shared<WebSocketClient>(io));
    std::optional<Error> completion;
    session->async_start(
        loopback_url(acceptor),
        net::bind_cancellation_slot(stop.slot(),
                                    [&](Error error) { completion = error; }));
    stop.emit(net::cancellation_type::terminal);
    io.run_for(2s);

    EXPECT_EQ(completion, net::error::operation_aborted);
    acceptor.non_blocking(true);
    Error accept_error;
    auto unexpected_peer = acceptor.accept(accept_error);
    EXPECT_EQ(accept_error, net::error::would_block);
}

TEST(WebSocketLoopback,
     ExecutorDestructionDiscardsClientUpgradeWithoutLeaking) {
    net::io_context io;
    tcp::acceptor acceptor(io,
                           tcp::endpoint(net::ip::address_v4::loopback(), 0));
    bool saw_upgrade = false;
    bool peer_closed = false;
    net::co_spawn(io,
                  stall_upgrade(
                      acceptor,
                      [&] {
                          saw_upgrade = true;
                          io.stop();
                      },
                      peer_closed),
                  net::detached_t{});
    auto connection = Client::connect(io, loopback_url(acceptor));
    auto future = connection.as_boost_future();
    io.run_for(2s);
    EXPECT_TRUE(saw_upgrade);
    EXPECT_EQ(future.wait_for(0s), std::future_status::timeout);
}

} // namespace
} // namespace bidi::core
