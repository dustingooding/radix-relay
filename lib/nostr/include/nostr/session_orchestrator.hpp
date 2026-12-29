#pragma once

#include <algorithm>
#include <async/async_queue.hpp>
#include <bit>
#include <boost/asio/bind_executor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/experimental/channel_error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <chrono>
#include <concepts/request_tracker.hpp>
#include <concepts/signal_bridge.hpp>
#include <core/error_logging.hpp>
#include <core/events.hpp>
#include <core/uuid_generator.hpp>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <internal_use_only/config.hpp>
#include <memory>
#include <nlohmann/json.hpp>
#include <nostr/events.hpp>
#include <nostr/message_handler.hpp>
#include <nostr/protocol.hpp>
#include <optional>
#include <set>
#include <signal_types/signal_types.hpp>
#include <spdlog/spdlog.h>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace radix_relay::nostr {

/**
 * @brief Information about a discovered prekey bundle.
 */
struct discovered_bundle
{
  std::string rdx_fingerprint;///< RDX fingerprint from bundle
  std::string nostr_pubkey;///< Nostr public key
  std::string bundle_base64;///< Base64-encoded bundle data
  std::string event_id;///< Nostr event ID
};

/**
 * @brief Orchestrates Nostr sessions, message handling, and bundle management.
 *
 * @tparam Bridge Type satisfying the signal_bridge concept
 * @tparam Tracker Type satisfying the request_tracker concept
 *
 * Coordinates between Signal Protocol operations, Nostr transport, and presentation layer.
 * Handles incoming Nostr events, processes encrypted messages, manages bundle discovery,
 * and publishes outgoing messages to relays.
 */
template<concepts::signal_bridge Bridge, concepts::request_tracker Tracker>
struct session_orchestrator : public std::enable_shared_from_this<session_orchestrator<Bridge, Tracker>>
{
  /**
   * @brief Constructs a session orchestrator.
   *
   * @param bridge Signal Protocol bridge
   * @param tracker Request tracker for Nostr responses
   * @param io_context Boost.Asio io_context
   * @param in_queue Queue for incoming session orchestrator events
   * @param transport_out_queue Queue for outgoing transport commands
   * @param presentation_out_queue Queue for outgoing presentation events
   * @param connection_monitor_out_queue Queue for outgoing transport status events
   * @param timeout Default timeout for relay requests
   */
  session_orchestrator(const std::shared_ptr<Bridge> &bridge,
    const std::shared_ptr<Tracker> &tracker,
    const std::shared_ptr<boost::asio::io_context> &io_context,
    const std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> &in_queue,
    const std::shared_ptr<async::async_queue<core::events::transport::in_t>> &transport_out_queue,
    const std::shared_ptr<async::async_queue<core::events::presentation_event_variant_t>> &presentation_out_queue,
    const std::shared_ptr<async::async_queue<core::events::connection_monitor::in_t>> &connection_monitor_out_queue,
    std::chrono::milliseconds timeout = std::chrono::seconds(15))
    : bridge_(bridge), handler_(bridge_), tracker_(tracker), request_timeout_(timeout), io_context_(io_context),
      in_queue_(in_queue), transport_out_queue_(transport_out_queue), presentation_out_queue_(presentation_out_queue),
      connection_monitor_out_queue_(connection_monitor_out_queue)
  {}

  /**
   * @brief Processes a single event from the queue.
   *
   * @param cancel_slot Optional cancellation slot
   * @return Awaitable that completes after processing one event
   */
  // NOLINTNEXTLINE(performance-unnecessary-value-param)
  auto run_once(std::shared_ptr<boost::asio::cancellation_slot> cancel_slot = nullptr) -> boost::asio::awaitable<void>
  {
    auto evt = co_await in_queue_->pop(cancel_slot);
    dispatch(evt);
    co_return;
  }

  /**
   * @brief Continuously processes events until cancelled.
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
        core::log_errors("session_orchestrator", [&]() -> void { dispatch(event); });
      }
    } catch (const boost::system::system_error &e) {
      if (e.code() == boost::asio::error::operation_aborted
          or e.code() == boost::asio::experimental::error::channel_cancelled
          or e.code() == boost::asio::experimental::error::channel_closed) {
        spdlog::debug("[session_orchestrator] Cancelled, exiting run loop");
        co_return;
      } else {
        spdlog::error("[session_orchestrator] Unexpected error in run loop: {}", e.what());
        throw;
      }
    }
  }

private:
  /// Whether to publish messages again that a relay has not accepted
  enum class resend : std::uint8_t { no, yes };

  enum class announcement_type : std::uint8_t { bundle, withdrawal };
  enum class announcement_outcome : std::uint8_t { unknown, not_accepted, accepted };

  /// Our newest bundle announcement or withdrawal, as far as it was sent since the start
  struct sent_announcement
  {
    std::string event_id{};
    announcement_type type{};
    std::set<std::string> undecided_relays{};///< URLs of the relays that have not answered
    announcement_outcome outcome{};///< What the user knows
  };

  /// Message that was published without a positive answer so far
  struct published_message
  {
    std::string peer_rdx;///< RDX fingerprint of the recipient
    std::set<std::string> undecided_relays{};///< URLs of the relays that have not refused it
    bool is_reported{ false };///< Whether the user knows that it is waiting
  };

  /**
   * @brief Passes an event to its handler.
   *
   * @param event Event from the queue
   */
  auto dispatch(const core::events::session_orchestrator::in_t &event) -> void
  {
    std::visit([this](const auto &evt) { this->handle(evt); }, event);
  }

  /**
   * @brief Returns the list of discovered prekey bundles.
   *
   * @return Reference to discovered bundles vector
   */
  [[nodiscard]] auto get_discovered_bundles() const -> const std::vector<discovered_bundle> &
  {
    return discovered_bundles_;
  }

  std::shared_ptr<Bridge> bridge_;
  nostr::message_handler<Bridge> handler_;
  std::shared_ptr<Tracker> tracker_;
  std::chrono::milliseconds request_timeout_;
  std::shared_ptr<boost::asio::io_context> io_context_;
  std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> in_queue_;
  std::shared_ptr<async::async_queue<core::events::transport::in_t>> transport_out_queue_;
  std::shared_ptr<async::async_queue<core::events::presentation_event_variant_t>> presentation_out_queue_;
  std::shared_ptr<async::async_queue<core::events::connection_monitor::in_t>> connection_monitor_out_queue_;
  std::vector<discovered_bundle> discovered_bundles_;
  std::unordered_map<std::string, published_message> published_messages_;///< By event ID, until a relay accepts them
  std::set<std::string> connected_relays_;///< By URL
  sent_announcement announcement_;
  std::unordered_map<std::string, std::vector<std::string>> fetched_events_;///< By ID of the running subscription

  /**
   * @brief Emits an event to the transport queue.
   *
   * @param evt Event to forward to transport layer
   */
  auto emit_transport_event(core::events::transport::in_t evt) -> void { transport_out_queue_->push(std::move(evt)); }

  /**
   * @brief Emits an event to the presentation queue.
   *
   * @param evt Event to forward to presentation layer
   */
  auto emit_presentation_event(core::events::presentation_event_variant_t evt) -> void
  {
    presentation_out_queue_->push(std::move(evt));
  }

  /**
   * @brief Emits a transport status event for connection monitoring.
   *
   * @param evt Event to forward to connection monitor
   */
  auto emit_connection_monitor_event(core::events::connection_monitor::in_t evt) -> void
  {
    connection_monitor_out_queue_->push(std::move(evt));
  }

  /**
   * @brief Handles a send command by queueing the message, and publishing it if a relay is connected.
   *
   * @param cmd Send command with peer and message content
   */
  auto handle(const core::events::send &cmd) -> void
  {
    try {
      bridge_->queue_message(cmd.peer, { cmd.message.begin(), cmd.message.end() });
    } catch (const std::exception &e) {
      spdlog::error("[session_orchestrator] Message to {} failed: {}", cmd.peer, e.what());
      emit_presentation_event(core::events::message_sent{ .peer = cmd.peer, .event_id = "", .accepted = false });
      return;
    }

    if (not connected_relays_.empty()) {
      publish_messages(resend::no);
    } else {
      const auto contact = bridge_->lookup_contact(cmd.peer);
      emit_presentation_event(
        core::events::message_waiting{ .peer = contact.rdx_fingerprint, .peer_alias = contact.user_alias });
    }
  }

  /**
   * @brief Publishes all messages again that no relay has accepted, and tells the user about unanswered ones.
   *
   * @param evt Retry request
   */
  auto handle(const core::events::retry_messages & /*evt*/) -> void
  {
    if (connected_relays_.empty()) { return; }

    for (auto &[event_id, message] : published_messages_) { report_waiting(message); }
    publish_messages(resend::yes);

    if (not announcement_.undecided_relays.empty()) { report_unaccepted_announcement(); }
    send_announcements(resend::yes);
  }

  /**
   * @brief Publishes the messages that no relay has accepted.
   *
   * @param again Whether to include messages that were published before
   * @param relay_url Relay to send those messages to, or empty for all relays. New messages go to all relays.
   */
  auto publish_messages(resend again, const std::string &relay_url = "") -> void
  {
    const auto prepared = bridge_->prepare_messages();

    for (const auto &message : prepared.failed) {
      spdlog::error("[session_orchestrator] Message to {} failed: {}", message.peer_rdx, message.reason);
      emit_presentation_event(core::events::message_sent{
        .peer = message.peer_rdx, .event_id = "", .accepted = false, .peer_alias = alias_of(message.peer_rdx) });
    }

    // Replaced events must not be reported any more
    std::erase_if(published_messages_, [&prepared](const auto &published) -> bool {
      return std::ranges::find(prepared.ready, published.first, &signal::outgoing_message::event_id)
             == prepared.ready.end();
    });
    for (const auto &message : prepared.ready) {
      const auto [published, is_new] =
        published_messages_.try_emplace(message.event_id, published_message{ .peer_rdx = message.peer_rdx });
      if (not is_new and again == resend::no) { continue; }

      const auto target = is_new ? std::string{} : relay_url;
      auto &undecided_relays = published->second.undecided_relays;
      if (target.empty()) {
        undecided_relays = connected_relays_;
      } else {
        undecided_relays.insert(target);
      }
      emit_transport_event(core::events::transport::send{ .message_id = core::uuid_generator::generate(),
        .bytes = nostr::message_handler<Bridge>::to_publish_request(message.event_json),
        .url = target });
    }
  }

  /**
   * @brief Handles a relay's answer to an event that may hold one of our messages.
   *
   * @param answer OK message from the relay
   * @param relay_url Relay that sent the answer
   */
  auto handle_message_answer(const nostr::protocol::ok &answer, const std::string &relay_url) -> void
  {
    if (answer.accepted) {
      const auto peer_rdx = bridge_->record_message_accepted(answer.event_id);
      published_messages_.erase(answer.event_id);
      if (peer_rdx.has_value()) {
        emit_presentation_event(core::events::message_sent{
          .peer = *peer_rdx, .event_id = answer.event_id, .accepted = true, .peer_alias = alias_of(*peer_rdx) });
      }
      return;
    }

    if (const auto message = published_messages_.find(answer.event_id); message != published_messages_.end()) {
      spdlog::warn("[session_orchestrator] {} refused a message: {}", relay_url, answer.message);
      message->second.undecided_relays.erase(relay_url);
      if (message->second.undecided_relays.empty()) { report_waiting(message->second); }
    }
  }

  /**
   * @brief Tells the user once that a published message is still waiting.
   *
   * @param message Message without a positive answer
   */
  auto report_waiting(published_message &message) -> void
  {
    if (message.is_reported) { return; }
    message.is_reported = true;
    emit_presentation_event(
      core::events::message_waiting{ .peer = message.peer_rdx, .peer_alias = alias_of(message.peer_rdx) });
  }

  /**
   * @brief Returns a contact's alias, or an empty string if there is none.
   *
   * @param peer_rdx RDX fingerprint of the contact
   */
  [[nodiscard]] auto alias_of(const std::string &peer_rdx) const -> std::string
  {
    try {
      return bridge_->lookup_contact(peer_rdx).user_alias;
    } catch (const std::exception &e) {
      spdlog::debug("[session_orchestrator] No alias for {}: {}", peer_rdx, e.what());
      return "";
    }
  }

  /**
   * @brief Handles a publish identity command by announcing a new bundle to every relay.
   *
   * Relays that are not connected get it later.
   *
   * @param cmd Publish identity command
   */
  auto handle(const core::events::publish_identity & /*cmd*/) -> void
  {
    std::ignore = bridge_->generate_prekey_bundle_announcement(std::string(radix_relay::cmake::project_version));
    if (connected_relays_.empty()) { report_announcement(announcement_type::bundle, false); }
    send_announcements(resend::no);
  }

  /**
   * @brief Handles an unpublish identity command by withdrawing the bundle from every relay.
   *
   * Relays that are not connected get the withdrawal later.
   *
   * @param cmd Unpublish identity command
   */
  auto handle(const core::events::unpublish_identity & /*cmd*/) -> void
  {
    std::ignore = bridge_->generate_empty_bundle_announcement(std::string(radix_relay::cmake::project_version));
    if (connected_relays_.empty()) { report_announcement(announcement_type::withdrawal, false); }
    send_announcements(resend::no);
  }

  /**
   * @brief Sends our bundle announcement or its withdrawal to every connected relay that has not accepted it.
   *
   * @param again Whether to include relays that have not answered yet
   */
  auto send_announcements(resend again) -> void
  {
    for (const auto &relay_url : connected_relays_) {
      const auto event_json = bridge_->announcement_for_relay(relay_url);
      if (not event_json.has_value()) { continue; }

      const auto event = nlohmann::json::parse(*event_json);
      const auto event_id = event.at("id").template get<std::string>();
      if (event_id != announcement_.event_id) {
        const auto is_withdrawal = event.at("content").template get<std::string>().empty();
        announcement_ = { .event_id = event_id,
          .type = is_withdrawal ? announcement_type::withdrawal : announcement_type::bundle };
      }

      const auto is_new = announcement_.undecided_relays.insert(relay_url).second;
      if (not is_new and again == resend::no) { continue; }
      emit_transport_event(core::events::transport::send{ .message_id = core::uuid_generator::generate(),
        .bytes = nostr::message_handler<Bridge>::to_publish_request(*event_json),
        .url = relay_url });
    }
  }

  /**
   * @brief Handles a relay's answer to an event that may be our bundle announcement.
   *
   * @param answer OK message from the relay
   * @param relay_url Relay that sent the answer
   */
  auto handle_announcement_answer(const nostr::protocol::ok &answer, const std::string &relay_url) -> void
  {
    if (answer.event_id != announcement_.event_id) { return; }

    announcement_.undecided_relays.erase(relay_url);
    if (answer.accepted) {
      bridge_->record_announcement_accepted(relay_url, answer.event_id);
      if (std::exchange(announcement_.outcome, announcement_outcome::accepted) != announcement_outcome::accepted) {
        report_announcement(announcement_.type, true);
      }
      return;
    }
    spdlog::warn("[session_orchestrator] {} refused our bundle: {}", relay_url, answer.message);
    if (announcement_.undecided_relays.empty()) { report_unaccepted_announcement(); }
  }

  /// Tells the user once that no relay has accepted our announcement so far
  auto report_unaccepted_announcement() -> void
  {
    if (announcement_.event_id.empty() or announcement_.outcome != announcement_outcome::unknown) { return; }
    announcement_.outcome = announcement_outcome::not_accepted;
    report_announcement(announcement_.type, false);
  }

  auto report_announcement(announcement_type type, bool accepted) -> void
  {
    if (type == announcement_type::withdrawal) {
      emit_presentation_event(core::events::bundle_withdrawn{ .accepted = accepted });
    } else {
      emit_presentation_event(
        core::events::bundle_published{ .event_id = accepted ? announcement_.event_id : "", .accepted = accepted });
    }
  }

  /**
   * @brief Handles a trust command by establishing session or updating alias.
   *
   * @param cmd Trust command with peer identifier and optional alias
   */
  auto handle(const core::events::trust &cmd) -> void
  {
    bool contact_exists = false;
    try {
      std::ignore = bridge_->lookup_contact(cmd.peer);
      contact_exists = true;
    } catch (const std::exception &e) {
      spdlog::debug("Contact {} not found, will check discovered bundles: {}", cmd.peer, e.what());
    }

    if (contact_exists) {
      if (not cmd.alias.empty()) {
        handler_.handle(cmd);
        spdlog::info("Updated alias for existing contact: {}", cmd.peer);
      }
      return;
    }

    auto bundle_iter = std::ranges::find_if(
      discovered_bundles_, [&cmd](const discovered_bundle &bundle) { return bundle.rdx_fingerprint == cmd.peer; });

    if (bundle_iter != discovered_bundles_.end()) {
      auto session_result =
        handler_.handle(core::events::establish_session{ .bundle_data = bundle_iter->bundle_base64 });
      if (session_result) {
        emit_presentation_event(*session_result);
        if (not cmd.alias.empty()) { handler_.handle(cmd); }
      }
    } else {
      spdlog::error(
        "Cannot establish session with {}: identity not found in discovered bundles and no existing contact", cmd.peer);
    }
  }

  /**
   * @brief Handles a subscribe command by sending subscription request to relay.
   *
   * @param cmd Subscribe command with JSON filter
   */
  auto handle(const core::events::subscribe &cmd) -> void
  {
    subscribe(cmd, "", []() -> void {});
  }

  /**
   * @brief Sends a subscription request to one relay or all relays.
   *
   * @param cmd Subscribe command with JSON filter
   * @param relay_url Relay to subscribe to, or empty for all relays
   * @param on_stored_events_delivered Called once a relay has sent every stored event
   */
  auto subscribe(const core::events::subscribe &cmd,
    const std::string &relay_url,
    std::function<void()> on_stored_events_delivered) -> void
  {
    boost::asio::co_spawn(
      *io_context_,
      // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
      [self = this->shared_from_this(), cmd, relay_url, on_delivered = std::move(on_stored_events_delivered)]()
        -> boost::asio::awaitable<void> {
        auto [subscription_id, bytes] = self->handler_.handle(cmd);

        core::events::transport::send transport_cmd{
          .message_id = core::uuid_generator::generate(), .bytes = std::move(bytes), .url = relay_url
        };
        self->emit_transport_event(transport_cmd);

        try {
          auto eose = co_await self->tracker_->template async_track<nostr::protocol::eose>(
            subscription_id, self->request_timeout_);
          on_delivered();
          self->emit_presentation_event(core::events::subscription_established{ eose.subscription_id });
        } catch (const std::exception &e) {
          spdlog::warn("[session_orchestrator] EOSE timeout for subscription: {} - {}", subscription_id, e.what());
          self->emit_presentation_event(core::events::subscription_established{ "" });
        }
      },
      core::log_coroutine_error("session_orchestrator"));
  }

  /**
   * @brief Handles a subscribe identities command by subscribing to bundle announcements.
   *
   * @param cmd Subscribe identities command
   */
  auto handle(const core::events::subscribe_identities & /*cmd*/) -> void { subscribe_to_identities(""); }

  /**
   * @brief Subscribes to bundle announcements.
   *
   * @param relay_url Relay to subscribe to, or empty for all relays
   */
  auto subscribe_to_identities(const std::string &relay_url) -> void
  {
    const auto subscription_id = core::uuid_generator::generate();
    nostr::protocol::validate_subscription_id(subscription_id);

    const auto kind_value = std::to_string(
      static_cast<std::underlying_type_t<nostr::protocol::kind>>(nostr::protocol::kind::bundle_announcement));
    const std::string subscription_json =
      R"(["REQ",")" + subscription_id + R"(",{"kinds":[)" + kind_value + R"(],"#d":["radix_prekey_bundle_v1"]}])";
    subscribe(core::events::subscribe{ .subscription_json = subscription_json }, relay_url, []() -> void {});
  }

  /**
   * @brief Handles a bundle announcement received event by storing discovered bundle.
   *
   * @param event Bundle announcement event with pubkey and bundle data
   */
  auto handle(const core::events::bundle_announcement_received &event) -> void
  {
    auto existing = std::ranges::find_if(
      discovered_bundles_, [&event](const auto &bundle) { return bundle.nostr_pubkey == event.pubkey; });

    if (existing != discovered_bundles_.end()) {
      existing->rdx_fingerprint = event.rdx_fingerprint;
      existing->bundle_base64 = event.bundle_content;
      existing->event_id = event.event_id;
    } else {
      discovered_bundles_.push_back(discovered_bundle{ .rdx_fingerprint = event.rdx_fingerprint,
        .nostr_pubkey = event.pubkey,
        .bundle_base64 = event.bundle_content,
        .event_id = event.event_id });
    }
  }

  /**
   * @brief Handles a bundle announcement removed event by deleting discovered bundle.
   *
   * @param event Bundle removal event with pubkey
   */
  auto handle(const core::events::bundle_announcement_removed &event) -> void
  {
    std::erase_if(discovered_bundles_, [&event](const auto &bundle) { return bundle.nostr_pubkey == event.pubkey; });
  }

  /**
   * @brief Handles a list identities command by emitting discovered identities.
   *
   * @param cmd List identities command
   */
  auto handle(const core::events::list_identities & /*cmd*/) -> void
  {
    std::vector<core::events::discovered_identity> identities;
    identities.reserve(discovered_bundles_.size());
    std::ranges::transform(discovered_bundles_, std::back_inserter(identities), [](const auto &bundle) {
      return core::events::discovered_identity{
        .rdx_fingerprint = bundle.rdx_fingerprint, .nostr_pubkey = bundle.nostr_pubkey, .event_id = bundle.event_id
      };
    });
    emit_presentation_event(core::events::identities_listed{ .identities = std::move(identities) });
  }

  /**
   * @brief Fetches every message that a relay has stored for us, and subscribes to new ones.
   *
   * Relays deliver only the newest events per request, so older ones are requested until nothing new arrives.
   *
   * @param relay_url URL of the relay
   */
  auto sync_messages(const std::string &relay_url) -> void
  {
    boost::asio::co_spawn(
      *io_context_,
      // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
      [self = this->shared_from_this(), relay_url]() -> boost::asio::awaitable<void> {
        const auto live_subscription_id = core::uuid_generator::generate();
        auto subscription_id = live_subscription_id;
        try {
          std::optional<std::string> request = self->bridge_->start_message_sync(relay_url, subscription_id);
          while (request.has_value()) {
            self->fetched_events_[subscription_id] = {};
            self->send_to_relay(relay_url, *request);
            co_await self->tracker_->template async_track<nostr::protocol::eose>(
              subscription_id, self->request_timeout_);

            const auto events = std::move(self->fetched_events_.extract(subscription_id).mapped());
            if (subscription_id != live_subscription_id) {
              self->send_to_relay(relay_url, nlohmann::json::array({ "CLOSE", subscription_id }).dump());
            }
            subscription_id = core::uuid_generator::generate();
            request = self->bridge_->continue_message_sync(relay_url, subscription_id, events);
          }
          self->emit_presentation_event(core::events::subscription_established{ live_subscription_id });
        } catch (const std::exception &e) {
          self->fetched_events_.erase(subscription_id);
          spdlog::warn("[session_orchestrator] Fetching messages from {} did not finish: {}", relay_url, e.what());
          self->emit_presentation_event(core::events::subscription_established{ "" });
        }
      },
      core::log_coroutine_error("session_orchestrator"));
  }

  /**
   * @brief Sends a Nostr request to one relay.
   *
   * @param relay_url URL of the relay
   * @param request_json Complete request
   */
  auto send_to_relay(const std::string &relay_url, const std::string &request_json) -> void
  {
    std::vector<std::byte> bytes(request_json.size());
    std::ranges::transform(
      request_json, bytes.begin(), [](char character) { return std::bit_cast<std::byte>(character); });
    emit_transport_event(core::events::transport::send{
      .message_id = core::uuid_generator::generate(), .bytes = std::move(bytes), .url = relay_url });
  }

  /**
   * @brief Handles incoming bytes by parsing and dispatching Nostr protocol messages.
   *
   * @param evt Bytes received event with raw data from transport
   */
  auto handle(const core::events::transport::bytes_received &evt) noexcept -> void
  {
    try {
      std::string json_str;
      json_str.resize(evt.bytes.size());
      std::ranges::transform(evt.bytes, json_str.begin(), [](std::byte byte) { return std::bit_cast<char>(byte); });

      try {
        auto parsed = nlohmann::json::parse(json_str);
        if (not parsed.is_array() or parsed.empty() or not parsed[0].is_string()) {
          nostr::events::incoming::unknown_protocol evt_inner{ json_str };
          handler_.handle(evt_inner);
          return;
        }

        const auto msg_type = parsed[0].get<std::string>();

        if (msg_type == "OK") {
          auto ok_msg = nostr::protocol::ok::deserialize(json_str);
          if (ok_msg) {
            tracker_->resolve(ok_msg->event_id, *ok_msg);
            handle_message_answer(*ok_msg, evt.url);
            handle_announcement_answer(*ok_msg, evt.url);
            nostr::events::incoming::ok evt_inner{ *ok_msg };
            handler_.handle(evt_inner);
          } else {
            nostr::events::incoming::unknown_protocol evt_inner{ json_str };
            handler_.handle(evt_inner);
          }
        } else if (msg_type == "EOSE") {
          auto eose_msg = nostr::protocol::eose::deserialize(json_str);
          if (eose_msg) {
            tracker_->resolve(eose_msg->subscription_id, *eose_msg);
            nostr::events::incoming::eose evt_inner{ *eose_msg };
            handler_.handle(evt_inner);
          } else {
            nostr::events::incoming::unknown_protocol evt_inner{ json_str };
            handler_.handle(evt_inner);
          }
        } else if (msg_type == "EVENT" and parsed.size() >= 3) {
          auto event_data = parsed[2];
          auto kind_value = event_data["kind"].get<std::uint32_t>();

          switch (static_cast<nostr::protocol::kind>(kind_value)) {
          case nostr::protocol::kind::gift_wrap: {
            if (const auto fetched = fetched_events_.find(parsed[1].get<std::string>());
              fetched != fetched_events_.end()) {
              fetched->second.push_back(event_data.dump());
            }

            const nostr::events::incoming::gift_wrap evt_inner{ event_data.dump() };

            if (auto result = handler_.handle(evt_inner)) {
              emit_presentation_event(*result);
              publish_new_bundle_if_needed();
            }
            break;
          }
          case nostr::protocol::kind::bundle_announcement: {
            const nostr::events::incoming::bundle_announcement evt_inner{ event_data.dump() };

            if (auto result = handler_.handle(evt_inner)) {
              std::visit(
                [this](auto &&inner_evt) {
                  handle(inner_evt);
                  emit_presentation_event(inner_evt);
                },
                *result);
            }
            break;
          }
          case nostr::protocol::kind::identity_announcement: {
            nostr::events::incoming::identity_announcement evt_inner{ nostr::protocol::event_data{
              .id = event_data["id"],
              .pubkey = event_data["pubkey"],
              .created_at = event_data["created_at"],
              .kind = event_data["kind"],
              .tags = event_data["tags"],
              .content = event_data["content"],
              .sig = event_data["sig"] } };

            handler_.handle(evt_inner);
            break;
          }
          case nostr::protocol::kind::session_request: {
            nostr::events::incoming::session_request evt_inner{ nostr::protocol::event_data{ .id = event_data["id"],
              .pubkey = event_data["pubkey"],
              .created_at = event_data["created_at"],
              .kind = event_data["kind"],
              .tags = event_data["tags"],
              .content = event_data["content"],
              .sig = event_data["sig"] } };

            handler_.handle(evt_inner);
            break;
          }
          case nostr::protocol::kind::node_status: {
            nostr::events::incoming::node_status evt_inner{ nostr::protocol::event_data{ .id = event_data["id"],
              .pubkey = event_data["pubkey"],
              .created_at = event_data["created_at"],
              .kind = event_data["kind"],
              .tags = event_data["tags"],
              .content = event_data["content"],
              .sig = event_data["sig"] } };

            handler_.handle(evt_inner);
            break;
          }
          default: {
            nostr::events::incoming::unknown_message evt_inner{ nostr::protocol::event_data{ .id = event_data["id"],
              .pubkey = event_data["pubkey"],
              .created_at = event_data["created_at"],
              .kind = event_data["kind"],
              .tags = event_data["tags"],
              .content = event_data["content"],
              .sig = event_data["sig"] } };

            handler_.handle(evt_inner);
            break;
          }
          }
        } else {
          nostr::events::incoming::unknown_protocol evt_inner{ json_str };
          handler_.handle(evt_inner);
        }
      } catch (const std::exception &e) {
        std::string error_msg(e.what());
        if (error_msg.find("old counter") != std::string::npos
            or error_msg.find("message with old") != std::string::npos) {
          try {
            auto parsed = nlohmann::json::parse(json_str);
            if (parsed.is_array() and parsed.size() >= 3 and parsed[2].contains("pubkey")
                and parsed[2].contains("id")) {
              spdlog::debug("[session_orchestrator] Ignored duplicate message from {} (event: {})",
                parsed[2]["pubkey"].get<std::string>().substr(0, 16),
                parsed[2]["id"].get<std::string>().substr(0, 16));
            } else {
              spdlog::debug("[session_orchestrator] Ignored duplicate message: {}", error_msg);
            }
          } catch (...) {
            spdlog::debug("[session_orchestrator] Ignored duplicate message: {}", error_msg);
          }
        } else {
          spdlog::warn("[session_orchestrator] Failed to parse message: {} - Raw: {}", error_msg, json_str);
          nostr::events::incoming::unknown_protocol evt_inner{ json_str };
          handler_.handle(evt_inner);
        }
      }
    } catch (const std::bad_alloc &e) {
      spdlog::error("[session_orchestrator] Failed to process bytes_received event: {}", e.what());
    }
  }

  /**
   * @brief Handles a connect command by forwarding to transport layer.
   *
   * @param evt Connect event with relay URL
   */
  auto handle(const core::events::connect &evt) -> void
  {
    spdlog::info("[session_orchestrator] Connecting to relay: {}", evt.relay);
    emit_transport_event(core::events::transport::connect{ .url = evt.relay });
  }

  /**
   * @brief Rotates old keys, and makes sure that every connected relay gets our newest bundle or its withdrawal.
   *
   * Never publishes a bundle for a user who did not ask for it, or who withdrew it. Does nothing while disconnected,
   * because the new bundle could not be published. Connecting runs it again.
   *
   * @param evt Key maintenance request
   */
  auto handle(const core::events::maintain_keys & /*evt*/) -> void
  {
    if (connected_relays_.empty()) { return; }

    std::ignore = bridge_->perform_key_maintenance();

    publish_new_bundle_if_needed();
    send_announcements(resend::no);
  }

  /// Replaces our bundle if one of its keys was used or rotated, unless the user has withdrawn it
  auto publish_new_bundle_if_needed() -> void
  {
    if (not bridge_->needs_new_bundle()) { return; }

    spdlog::info("[session_orchestrator] Our bundle does not hold our newest keys, publishing a new one");
    handle(core::events::publish_identity{});
  }

  /**
   * @brief Saves a relay that the user has added, so that the app connects to it at the next start.
   *
   * @param evt Relay added event from transport
   */
  auto handle(const core::events::transport::relay_added &evt) -> void { bridge_->save_relay(evt.url); }

  /**
   * @brief Handles transport connected event by performing key maintenance and subscribing.
   *
   * @param evt Connected event from transport
   */
  auto handle(const core::events::transport::connected &evt) -> void
  {
    emit_connection_monitor_event(evt);

    spdlog::info("[session_orchestrator] Connected to {}, performing key maintenance", evt.url);
    connected_relays_.insert(evt.url);
    handle(core::events::maintain_keys{});

    spdlog::info("[session_orchestrator] Subscribing to identities and messages");
    subscribe_to_identities(evt.url);
    sync_messages(evt.url);
    publish_messages(resend::yes, evt.url);
  }

  /**
   * @brief Handles transport connection failure event.
   *
   * @param evt Connect failed event with error message
   */
  auto handle(const core::events::transport::connect_failed &evt) -> void
  {
    emit_connection_monitor_event(evt);

    connected_relays_.erase(evt.url);
    spdlog::error("[session_orchestrator] Connecting to {} failed: {}", evt.url, evt.error_message);
    std::ignore = bridge_;
  }

  /**
   * @brief Handles transport sent confirmation event.
   *
   * @param evt Sent event from transport
   */
  auto handle(const core::events::transport::sent & /*evt*/) -> void
  {
    spdlog::debug("[session_orchestrator] Transport sent");
    std::ignore = bridge_;
  }

  /**
   * @brief Handles transport send failure event.
   *
   * @param evt Send failed event with error message
   */
  auto handle(const core::events::transport::send_failed &evt) -> void
  {
    emit_connection_monitor_event(evt);

    spdlog::error("[session_orchestrator] Sending to {} failed: {}", evt.url, evt.error_message);
    std::ignore = bridge_;
  }

  /**
   * @brief Handles transport disconnection event.
   *
   * @param evt Disconnected event from transport
   */
  auto handle(const core::events::transport::disconnected &evt) -> void
  {
    emit_connection_monitor_event(evt);

    spdlog::info("[session_orchestrator] Disconnected from {}", evt.url);
    connected_relays_.erase(evt.url);
    announcement_.undecided_relays.erase(evt.url);
    if (evt.is_final) { bridge_->forget_relay(evt.url); }
  }
};

}// namespace radix_relay::nostr
