#pragma once

#include <async/async_queue.hpp>
#include <concepts/transport_stream.hpp>
#include <core/error_logging.hpp>
#include <core/events.hpp>
#include <core/reconnect_backoff.hpp>
#include <core/uuid_generator.hpp>

#include <boost/asio.hpp>
#include <boost/asio/experimental/channel_error.hpp>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace radix_relay::nostr {

/**
 * @brief Nostr WebSocket transport layer.
 *
 * @tparam WebSocketStream Type satisfying the transport_stream concept
 *
 * Manages WebSocket connection to Nostr relays, handling connection lifecycle,
 * message sending/receiving, and forwarding parsed events to the session orchestrator.
 */
template<concepts::transport_stream WebSocketStream> struct transport
{
  /**
   * @brief Constructs a Nostr transport.
   *
   * @param websocket_stream WebSocket stream implementation
   * @param io_context Boost.Asio io_context for async operations
   * @param in_queue Queue for incoming transport commands
   * @param to_session_queue Queue for outgoing events to session orchestrator
   * @param delays How long to wait before connecting again
   */
  transport(const std::shared_ptr<WebSocketStream> &websocket_stream,
    const std::shared_ptr<boost::asio::io_context> &io_context,
    const std::shared_ptr<async::async_queue<core::events::transport::in_t>> &in_queue,
    const std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> &to_session_queue,
    core::reconnect_delays delays = {})
    : ws_(websocket_stream), io_context_(io_context), in_queue_(in_queue), to_session_queue_(to_session_queue),
      backoff_(delays), reconnect_timer_(*io_context)
  {}

  ~transport()
  {
    in_queue_->close();
    if (connected_) {
      connected_ = false;
      ws_->async_close([](const boost::system::error_code & /*error*/, std::size_t /*bytes*/) {});
    }
  }

  transport(const transport &) = delete;
  auto operator=(const transport &) -> transport & = delete;
  transport(transport &&) = delete;
  auto operator=(transport &&) -> transport & = delete;

  /**
   * @brief Processes a single transport command from the queue.
   *
   * @param cancel_slot Optional cancellation slot
   * @return Awaitable that completes after processing one command
   */
  // NOLINTNEXTLINE(performance-unnecessary-value-param)
  auto run_once(std::shared_ptr<boost::asio::cancellation_slot> cancel_slot = nullptr) -> boost::asio::awaitable<void>
  {
    auto cmd = co_await in_queue_->pop(cancel_slot);
    dispatch(cmd);
    co_return;
  }

  /**
   * @brief Continuously processes transport commands until cancelled.
   *
   * An event that cannot be handled is logged, and the next one is processed.
   *
   * @param cancel_slot Optional cancellation slot
   * @return Awaitable that runs until cancellation or error
   */
  // NOLINTNEXTLINE(performance-unnecessary-value-param)
  auto run(std::shared_ptr<boost::asio::cancellation_slot> cancel_slot = nullptr) -> boost::asio::awaitable<void>
  {
    try {
      while (true) {
        const auto event = co_await in_queue_->pop(cancel_slot);
        core::log_errors("transport", [&]() -> void { dispatch(event); });
      }
    } catch (const boost::system::system_error &e) {
      if (e.code() == boost::asio::error::operation_aborted
          or e.code() == boost::asio::experimental::error::channel_cancelled
          or e.code() == boost::asio::experimental::error::channel_closed) {
        spdlog::debug("[transport] Cancelled, exiting run loop");
        co_return;
      } else {
        spdlog::error("[transport] Unexpected error in run loop: {}", e.what());
        throw;
      }
    }
  }

private:
  /**
   * @brief Passes an event to its handler.
   *
   * @param event Event from the queue
   */
  auto dispatch(const core::events::transport::in_t &event) -> void
  {
    std::visit([this](const auto &evt) { this->handle(evt); }, event);
  }

  bool connected_{ false };
  std::shared_ptr<WebSocketStream> ws_;
  std::shared_ptr<boost::asio::io_context> io_context_;
  std::shared_ptr<async::async_queue<core::events::transport::in_t>> in_queue_;
  std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> to_session_queue_;
  static constexpr std::size_t max_message_size = 1024UL * 1024UL;
  std::vector<std::byte> read_buffer_ = std::vector<std::byte>(max_message_size);
  std::deque<core::events::transport::send> unsent_messages_;///< Oldest first; the first is being written
  std::uint64_t connection_id_{ 0 };///< Tells results of the current connection from those of earlier ones

  std::string relay_url_;///< Relay of the last connect command
  core::reconnect_backoff backoff_;
  boost::asio::steady_timer reconnect_timer_;
  std::chrono::steady_clock::time_point connected_at_;

  std::string host_;
  std::string port_;
  std::string path_;

  /**
   * @brief Emits an event to the session orchestrator queue.
   *
   * @param evt Event to forward
   */
  auto emit_event(core::events::session_orchestrator::in_t evt) -> void { to_session_queue_->push(std::move(evt)); }

  /**
   * @brief Parses a WebSocket URL into host, port, and path components.
   *
   * @param address URL to parse (supports wss:// scheme)
   * @throws std::runtime_error if insecure ws:// scheme is used
   */
  auto parse_url(const std::string_view address) -> void
  {
    std::string addr_str(address);

    if (addr_str.starts_with("ws://")) {
      throw std::runtime_error("Insecure WebSocket (ws://) not supported. Use wss:// for security.");
    }

    port_ = "443";
    path_ = "/";

    static constexpr size_t wss_prefix_length = 6;

    if (addr_str.starts_with("wss://")) {
      addr_str = addr_str.substr(wss_prefix_length);
      port_ = "443";
    } else if (not addr_str.starts_with("http")) {
      port_ = "443";
    }

    auto slash_pos = addr_str.find('/');
    if (slash_pos != std::string::npos) {
      host_ = addr_str.substr(0, slash_pos);
      path_ = addr_str.substr(slash_pos);
    } else {
      host_ = addr_str;
    }

    auto colon_pos = host_.find(':');
    if (colon_pos != std::string::npos) {
      port_ = host_.substr(colon_pos + 1);
      host_.resize(colon_pos);
    }
  }

  /**
   * @brief Initiates an asynchronous read operation.
   */
  auto start_read() -> void
  {
    ws_->async_read(boost::asio::buffer(read_buffer_),
      [this, connection_id = connection_id_](const boost::system::error_code &error, std::size_t bytes_transferred) {
        if (connection_id == connection_id_) { process_read(error, bytes_transferred); }
      });
  }

  /**
   * @brief Processes data from a completed read operation.
   *
   * @param error Error code from read operation
   * @param bytes_transferred Number of bytes read
   */
  auto process_read(const boost::system::error_code &error, std::size_t bytes_transferred) -> void
  {
    if (error) {
      spdlog::warn("[transport] Connection lost: {}", error.message());
      abandon_connection("Connection lost");
      emit_event(core::events::transport::disconnected{ .type = core::events::transport_type::internet });
      backoff_.connection_lasted(std::chrono::steady_clock::now() - connected_at_);
      connect_later();
      return;
    }

    if (bytes_transferred > 0) {
      std::vector<std::byte> bytes(
        read_buffer_.begin(), read_buffer_.begin() + static_cast<std::ptrdiff_t>(bytes_transferred));
      emit_event(core::events::transport::bytes_received{ .bytes = std::move(bytes) });
    }
    start_read();
  }

  /**
   * @brief Fails unsent messages and ignores everything the current connection still reports.
   *
   * @param reason Error message for the unsent messages
   */
  auto abandon_connection(const std::string &reason) -> void
  {
    ++connection_id_;
    connected_ = false;
    for (const auto &message : std::exchange(unsent_messages_, {})) { emit_send_failed(message.message_id, reason); }
  }

  /**
   * @brief Emits a send failure event.
   *
   * @param message_id ID of the message that was not sent
   * @param reason Error message
   */
  auto emit_send_failed(const std::string &message_id, const std::string &reason) -> void
  {
    emit_event(core::events::transport::send_failed{
      .message_id = message_id, .error_message = reason, .type = core::events::transport_type::internet });
  }

  /**
   * @brief Connects again after a delay, unless another command changes the connection first.
   */
  auto connect_later() -> void
  {
    const auto delay = backoff_.next_delay();
    spdlog::info("[transport] Connecting to {} again in {} ms", relay_url_, delay.count());
    reconnect_timer_.expires_after(delay);
    reconnect_timer_.async_wait([this, connection_id = connection_id_](const boost::system::error_code &error) {
      if (error or connection_id != connection_id_) { return; }
      open_connection();
    });
  }

  /**
   * @brief Handles a connect command by replacing any existing WebSocket connection.
   *
   * Stays connected to the relay until another connect or disconnect command.
   *
   * @param evt Connect event with relay URL
   */
  auto handle(const core::events::transport::connect &evt) -> void
  {
    try {
      parse_url(evt.url);
    } catch (const std::runtime_error &e) {
      core::events::transport::connect_failed failed{
        .url = evt.url, .error_message = e.what(), .type = core::events::transport_type::internet
      };
      emit_event(std::move(failed));
      return;
    }

    relay_url_ = evt.url;
    backoff_.reset();
    open_connection();
  }

  /**
   * @brief Connects to the current relay.
   */
  auto open_connection() -> void
  {
    reconnect_timer_.cancel();
    abandon_connection("Connection replaced");
    ws_->async_connect({ .host = host_, .port = port_, .path = path_ },
      [this, connection_id = connection_id_, url = relay_url_](
        const boost::system::error_code &error_code, std::size_t /*bytes*/) {
        if (connection_id != connection_id_) { return; }

        if (not error_code) {
          connected_ = true;
          connected_at_ = std::chrono::steady_clock::now();
          start_read();
          core::events::transport::connected connected_evt{ .url = url,
            .type = core::events::transport_type::internet };
          emit_event(std::move(connected_evt));
        } else {
          core::events::transport::connect_failed failed{
            .url = url, .error_message = error_code.message(), .type = core::events::transport_type::internet
          };
          emit_event(std::move(failed));
          connect_later();
        }
      });
  }

  /**
   * @brief Handles a send command by transmitting bytes over WebSocket.
   *
   * @param evt Send event with message ID and data bytes
   */
  auto handle(const core::events::transport::send &evt) -> void
  {
    if (not connected_) {
      emit_send_failed(evt.message_id, "Not connected");
      return;
    }

    unsent_messages_.push_back(evt);
    if (unsent_messages_.size() == 1) { write_next_message(); }
  }

  /**
   * @brief Writes the oldest unsent message. The WebSocket allows only one write at a time.
   */
  auto write_next_message() -> void
  {
    const auto data = std::make_shared<const std::vector<std::byte>>(unsent_messages_.front().bytes);

    ws_->async_write(std::span<const std::byte>(*data),
      [this, connection_id = connection_id_, data](
        const boost::system::error_code &error, std::size_t bytes_transferred) {
        if (connection_id != connection_id_) { return; }

        const auto message_id = unsent_messages_.front().message_id;
        unsent_messages_.pop_front();
        if (error) {
          spdlog::error("[transport] Write failed: {} (attempted {} bytes)", error.message(), data->size());
          emit_send_failed(message_id, error.message());
        } else {
          spdlog::trace("[transport] Wrote {} bytes", bytes_transferred);
          emit_event(
            core::events::transport::sent{ .message_id = message_id, .type = core::events::transport_type::internet });
        }
        if (not unsent_messages_.empty()) { write_next_message(); }
      });
  }

  /**
   * @brief Handles a disconnect command by closing the WebSocket connection.
   *
   * @param evt Disconnect event
   */
  auto handle(const core::events::transport::disconnect & /*evt*/) -> void
  {
    reconnect_timer_.cancel();
    abandon_connection("Disconnected");
    ws_->async_close(
      [this, connection_id = connection_id_](const boost::system::error_code & /*error*/, std::size_t /*bytes*/) {
        if (connection_id != connection_id_) { return; }
        emit_event(core::events::transport::disconnected{ .type = core::events::transport_type::internet });
      });
  }
};

}// namespace radix_relay::nostr
