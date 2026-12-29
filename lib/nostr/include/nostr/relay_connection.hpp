#pragma once

#include <async/async_queue.hpp>
#include <concepts/transport_stream.hpp>
#include <core/events.hpp>
#include <core/reconnect_backoff.hpp>
#include <nostr/relay_address.hpp>

#include <boost/asio.hpp>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace radix_relay::nostr {

/**
 * @brief Connection to one Nostr relay, which is opened again whenever it is lost.
 *
 * Must be owned by a std::shared_ptr. Destroying it closes the connection.
 *
 * @tparam WebSocketStream Type satisfying the transport_stream concept
 */
template<concepts::transport_stream WebSocketStream>
class relay_connection : public std::enable_shared_from_this<relay_connection<WebSocketStream>>
{
public:
  /**
   * @brief Constructs a connection without opening it.
   *
   * @param address Address of the relay
   * @param websocket_stream WebSocket stream that only this connection uses
   * @param io_context Boost.Asio io_context for async operations
   * @param to_session_queue Queue for outgoing events to session orchestrator
   * @param delays How long to wait before connecting again
   */
  relay_connection(relay_address address,
    const std::shared_ptr<WebSocketStream> &websocket_stream,
    const std::shared_ptr<boost::asio::io_context> &io_context,
    const std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> &to_session_queue,
    core::reconnect_delays delays)
    : address_(std::move(address)), url_(address_.to_url()), ws_(websocket_stream), to_session_queue_(to_session_queue),
      backoff_(delays), reconnect_timer_(*io_context)
  {}

  ~relay_connection()
  {
    ws_->async_close([](const boost::system::error_code & /*error*/, std::size_t /*bytes*/) -> void {});
  }

  relay_connection(const relay_connection &) = delete;
  auto operator=(const relay_connection &) -> relay_connection & = delete;
  relay_connection(relay_connection &&) = delete;
  auto operator=(relay_connection &&) -> relay_connection & = delete;

  [[nodiscard]] auto is_connected() const -> bool { return connected_; }

  /// Connects without delay, replacing any existing connection
  auto connect() -> void
  {
    backoff_.reset();
    open();
  }

  /**
   * @brief Fails every unsent message, and stops connecting again.
   *
   * @param reason Error message for the unsent messages
   */
  auto abandon(const std::string &reason) -> void
  {
    reconnect_timer_.cancel();
    ++connection_id_;
    connected_ = false;
    for (const auto &message : std::exchange(unsent_messages_, {})) { emit_send_failed(message.message_id, reason); }
  }

  /**
   * @brief Sends data once everything before it has been sent.
   *
   * @param message Message ID and data
   */
  auto send(const core::events::transport::send &message) -> void
  {
    if (not connected_) {
      emit_send_failed(message.message_id, "Not connected");
      return;
    }

    unsent_messages_.push_back(message);
    if (unsent_messages_.size() == 1) { write_next_message(); }
  }

private:
  static constexpr std::size_t max_message_size = 1024UL * 1024UL;

  relay_address address_;
  std::string url_;
  std::shared_ptr<WebSocketStream> ws_;
  std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> to_session_queue_;
  core::reconnect_backoff backoff_;
  boost::asio::steady_timer reconnect_timer_;
  std::chrono::steady_clock::time_point connected_at_;
  bool connected_{ false };
  std::uint64_t connection_id_{ 0 };///< Tells results of the current connection from those of earlier ones
  std::deque<core::events::transport::send> unsent_messages_;///< Oldest first; the first is being written
  /// Shared with the pending read, which may outlive this object
  std::shared_ptr<std::vector<std::byte>> read_buffer_{ std::make_shared<std::vector<std::byte>>(max_message_size) };

  auto emit_event(core::events::session_orchestrator::in_t evt) -> void { to_session_queue_->push(std::move(evt)); }

  auto emit_send_failed(const std::string &message_id, const std::string &reason) -> void
  {
    emit_event(core::events::transport::send_failed{
      .message_id = message_id, .error_message = reason, .type = core::events::transport_type::internet, .url = url_ });
  }

  /**
   * @brief Wraps a handler so that it does nothing once this connection has been replaced or destroyed.
   *
   * @param handler Called with this object, the error code and the number of bytes
   */
  template<typename Handler> [[nodiscard]] auto while_current(Handler handler)
  {
    return [weak_self = this->weak_from_this(), connection_id = connection_id_, handler = std::move(handler)](
             const boost::system::error_code &error, std::size_t bytes = 0) -> void {
      const auto self = weak_self.lock();
      if (self != nullptr and connection_id == self->connection_id_) { handler(*self, error, bytes); }
    };
  }

  auto open() -> void
  {
    abandon("Connection replaced");
    ws_->async_connect({ .host = address_.host, .port = address_.port, .path = address_.path },
      while_current([](relay_connection &self, const boost::system::error_code &error, std::size_t /*bytes*/) -> void {
        if (error) {
          self.emit_event(core::events::transport::connect_failed{
            .url = self.url_, .error_message = error.message(), .type = core::events::transport_type::internet });
          self.connect_later();
          return;
        }

        self.connected_ = true;
        self.connected_at_ = std::chrono::steady_clock::now();
        self.read_next_message();
        self.emit_event(
          core::events::transport::connected{ .url = self.url_, .type = core::events::transport_type::internet });
      }));
  }

  auto connect_later() -> void
  {
    const auto delay = backoff_.next_delay();
    spdlog::info("[transport] Connecting to {} again in {} ms", url_, delay.count());
    reconnect_timer_.expires_after(delay);
    reconnect_timer_.async_wait(
      while_current([](relay_connection &self, const boost::system::error_code &error, std::size_t /*bytes*/) -> void {
        if (not error) { self.open(); }
      }));
  }

  auto read_next_message() -> void
  {
    ws_->async_read(boost::asio::buffer(*read_buffer_),
      while_current([buffer = read_buffer_](
                      relay_connection &self, const boost::system::error_code &error, std::size_t bytes) -> void {
        if (error) {
          self.handle_lost_connection(error);
          return;
        }
        if (bytes > 0) {
          self.emit_event(core::events::transport::bytes_received{
            .bytes = { buffer->begin(), buffer->begin() + static_cast<std::ptrdiff_t>(bytes) }, .url = self.url_ });
        }
        self.read_next_message();
      }));
  }

  auto handle_lost_connection(const boost::system::error_code &error) -> void
  {
    spdlog::warn("[transport] Connection to {} lost: {}", url_, error.message());
    abandon("Connection lost");
    emit_event(core::events::transport::disconnected{ .type = core::events::transport_type::internet, .url = url_ });
    backoff_.connection_lasted(std::chrono::steady_clock::now() - connected_at_);
    connect_later();
  }

  /// Writes the oldest unsent message. The WebSocket allows only one write at a time.
  auto write_next_message() -> void
  {
    const auto data = std::make_shared<const std::vector<std::byte>>(unsent_messages_.front().bytes);

    ws_->async_write(std::span<const std::byte>(*data),
      while_current(
        [data](relay_connection &self, const boost::system::error_code &error, std::size_t /*bytes*/) -> void {
          const auto message_id = self.unsent_messages_.front().message_id;
          self.unsent_messages_.pop_front();
          if (error) {
            spdlog::error("[transport] Write to {} failed: {}", self.url_, error.message());
            self.emit_send_failed(message_id, error.message());
          } else {
            self.emit_event(core::events::transport::sent{
              .message_id = message_id, .type = core::events::transport_type::internet, .url = self.url_ });
          }
          if (not self.unsent_messages_.empty()) { self.write_next_message(); }
        }));
  }
};

}// namespace radix_relay::nostr
