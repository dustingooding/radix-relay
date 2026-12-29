#pragma once

#include <async/async_queue.hpp>
#include <concepts/transport_stream.hpp>
#include <core/error_logging.hpp>
#include <core/events.hpp>
#include <core/reconnect_backoff.hpp>
#include <nostr/relay_address.hpp>
#include <nostr/relay_connection.hpp>

#include <boost/asio.hpp>
#include <boost/asio/experimental/channel_error.hpp>
#include <spdlog/spdlog.h>

#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace radix_relay::nostr {

/**
 * @brief Nostr WebSocket transport layer.
 *
 * Keeps a connection to every relay that the user has connected to, and passes data and status
 * changes of all of them to the session orchestrator.
 *
 * @tparam WebSocketStream Type satisfying the transport_stream concept
 */
template<concepts::transport_stream WebSocketStream> struct transport
{
  using stream_factory_t = std::function<std::shared_ptr<WebSocketStream>()>;

  /**
   * @brief Constructs a Nostr transport.
   *
   * @param make_stream Creates the WebSocket stream for one relay
   * @param io_context Boost.Asio io_context for async operations
   * @param in_queue Queue for incoming transport commands
   * @param to_session_queue Queue for outgoing events to session orchestrator
   * @param delays How long to wait before connecting to a relay again
   */
  transport(stream_factory_t make_stream,
    const std::shared_ptr<boost::asio::io_context> &io_context,
    const std::shared_ptr<async::async_queue<core::events::transport::in_t>> &in_queue,
    const std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> &to_session_queue,
    core::reconnect_delays delays = {})
    : make_stream_(std::move(make_stream)), io_context_(io_context), in_queue_(in_queue),
      to_session_queue_(to_session_queue), delays_(delays)
  {}

  ~transport() { in_queue_->close(); }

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
  using connection_t = relay_connection<WebSocketStream>;

  stream_factory_t make_stream_;
  std::shared_ptr<boost::asio::io_context> io_context_;
  std::shared_ptr<async::async_queue<core::events::transport::in_t>> in_queue_;
  std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> to_session_queue_;
  core::reconnect_delays delays_;
  std::map<std::string, std::shared_ptr<connection_t>> relays_;///< By URL

  /**
   * @brief Passes an event to its handler.
   *
   * @param event Event from the queue
   */
  auto dispatch(const core::events::transport::in_t &event) -> void
  {
    std::visit([this](const auto &evt) { this->handle(evt); }, event);
  }

  /**
   * @brief Emits an event to the session orchestrator queue.
   *
   * @param evt Event to forward
   */
  auto emit_event(core::events::session_orchestrator::in_t evt) -> void { to_session_queue_->push(std::move(evt)); }

  /**
   * @brief Adds a relay, or connects to a known one again without delay.
   *
   * Stays connected to the relay until a disconnect command.
   *
   * @param evt Connect event with relay URL
   */
  auto handle(const core::events::transport::connect &evt) -> void
  {
    try {
      const auto address = relay_address::parse(evt.url);
      auto &relay = relays_[address.to_url()];
      if (relay == nullptr) {
        relay = std::make_shared<connection_t>(address, make_stream_(), io_context_, to_session_queue_, delays_);
        emit_event(core::events::transport::relay_added{ .url = address.to_url() });
      }
      relay->connect();
    } catch (const std::runtime_error &e) {
      emit_event(core::events::transport::connect_failed{
        .url = evt.url, .error_message = e.what(), .type = core::events::transport_type::internet });
    }
  }

  /**
   * @brief Sends data to one relay, or to every connected relay.
   *
   * @param evt Send event with message ID, data and optional relay URL
   */
  auto handle(const core::events::transport::send &evt) -> void
  {
    bool has_receiver = false;
    for (const auto &[url, relay] : relays_) {
      if (evt.url.empty() ? relay->is_connected() : evt.url == url) {
        relay->send(evt);
        has_receiver = true;
      }
    }
    if (not has_receiver) {
      emit_event(core::events::transport::send_failed{ .message_id = evt.message_id,
        .error_message = "Not connected",
        .type = core::events::transport_type::internet,
        .url = evt.url });
    }
  }

  /**
   * @brief Forgets one relay, or all of them, and closes the connections.
   *
   * @param evt Disconnect event with optional relay URL
   */
  auto handle(const core::events::transport::disconnect &evt) -> void
  {
    const auto url = evt.url.empty() ? std::string{} : relay_address::parse(evt.url).to_url();
    const auto closed = std::erase_if(relays_, [&](const auto &entry) -> bool {
      const auto &[relay_url, relay] = entry;
      if (not url.empty() and url != relay_url) { return false; }
      relay->abandon("Disconnected");
      emit_event(core::events::transport::disconnected{
        .type = core::events::transport_type::internet, .url = relay_url, .is_final = true });
      return true;
    });
    if (closed == 0) { spdlog::warn("[transport] Not connected to {}", url.empty() ? "any relay" : url); }
  }
};

}// namespace radix_relay::nostr
