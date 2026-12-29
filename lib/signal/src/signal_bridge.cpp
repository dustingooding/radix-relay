#include <signal/signal_bridge.hpp>

#include <algorithm>
#include <iterator>

namespace radix_relay::signal {

auto bridge::get_node_fingerprint() const -> std::string
{
  return std::string(radix_relay::generate_node_fingerprint(*bridge_));
}

auto bridge::list_contacts() const -> std::vector<core::contact_info>
{
  auto rust_contacts = radix_relay::list_contacts(*bridge_);
  std::vector<core::contact_info> result;
  result.reserve(rust_contacts.size());

  std::ranges::transform(rust_contacts, std::back_inserter(result), [](const auto &contact) -> auto {
    return core::contact_info{
      .rdx_fingerprint = std::string(contact.rdx_fingerprint),
      .nostr_pubkey = std::string(contact.nostr_pubkey),
      .user_alias = std::string(contact.user_alias),
      .has_active_session = contact.has_active_session,
    };
  });

  return result;
}

auto bridge::queue_message(const std::string &peer, const std::vector<uint8_t> &bytes) const -> void
{
  radix_relay::queue_message(*bridge_, peer.c_str(), rust::Slice<const uint8_t>{ bytes.data(), bytes.size() });
}

auto bridge::prepare_messages() const -> prepared_messages
{
  const auto prepared = radix_relay::prepare_messages(*bridge_);
  prepared_messages result;

  std::ranges::transform(prepared.ready, std::back_inserter(result.ready), [](const auto &message) -> auto {
    return outgoing_message{ .peer_rdx = std::string(message.peer_rdx),
      .event_id = std::string(message.event_id),
      .event_json = std::string(message.event_json) };
  });
  std::ranges::transform(prepared.failed, std::back_inserter(result.failed), [](const auto &message) -> auto {
    return failed_message{ .peer_rdx = std::string(message.peer_rdx), .reason = std::string(message.reason) };
  });

  return result;
}

auto bridge::record_message_accepted(const std::string &event_id) const -> std::optional<std::string>
{
  const auto peer_rdx = radix_relay::record_message_accepted(*bridge_, event_id.c_str());
  if (peer_rdx.empty()) { return std::nullopt; }
  return std::string(peer_rdx);
}

auto bridge::unwrap_message(const std::string &event_json) const -> std::optional<received_message>
{
  auto result = radix_relay::unwrap_message(*bridge_, event_json.c_str());
  if (not result.has_message) { return std::nullopt; }

  return received_message{
    .sender_rdx = std::string(result.sender_rdx),
    .plaintext = { result.plaintext.begin(), result.plaintext.end() },
    .timestamp = result.timestamp,
  };
}

auto bridge::add_contact_and_establish_session_from_base64(const std::string &bundle, const std::string &alias) const
  -> std::string
{
  auto peer_rdx = radix_relay::add_contact_and_establish_session_from_base64(*bridge_, bundle.c_str(), alias.c_str());
  return std::string(peer_rdx);
}

auto bridge::read_bundle_announcement(const std::string &event_json) const -> std::optional<bundle_announcement_t>
{
  const auto announcement = radix_relay::read_bundle_announcement(*bridge_, event_json.c_str());
  switch (announcement.status) {
  case radix_relay::BundleStatus::Published:
    return published_bundle{
      .nostr_pubkey = std::string(announcement.nostr_pubkey),
      .rdx_fingerprint = std::string(announcement.rdx_fingerprint),
      .bundle_base64 = std::string(announcement.bundle_base64),
      .event_id = std::string(announcement.event_id),
    };
  case radix_relay::BundleStatus::Removed:
    return removed_bundle{ .nostr_pubkey = std::string(announcement.nostr_pubkey) };
  default:
    return std::nullopt;
  }
}

auto bridge::announcement_for_relay(const std::string &relay_url) const -> std::optional<std::string>
{
  const auto event_json = radix_relay::announcement_for_relay(*bridge_, relay_url.c_str());
  if (event_json.empty()) { return std::nullopt; }
  return std::string(event_json);
}

auto bridge::record_announcement_accepted(const std::string &relay_url, const std::string &event_id) const -> void
{
  radix_relay::record_announcement_accepted(*bridge_, relay_url.c_str(), event_id.c_str());
}

auto bridge::needs_new_bundle() const -> bool { return radix_relay::needs_new_bundle(*bridge_); }

auto bridge::save_relay(const std::string &relay_url) const -> void
{
  radix_relay::save_relay(*bridge_, relay_url.c_str());
}

auto bridge::forget_relay(const std::string &relay_url) const -> void
{
  radix_relay::forget_relay(*bridge_, relay_url.c_str());
}

auto bridge::saved_relays() const -> std::vector<std::string>
{
  const auto relays = radix_relay::saved_relays(*bridge_);
  std::vector<std::string> urls;
  urls.reserve(relays.size());
  std::ranges::transform(
    relays, std::back_inserter(urls), [](const auto &url) -> std::string { return std::string(url); });
  return urls;
}

auto bridge::generate_prekey_bundle_announcement(const std::string &version) const -> bundle_info
{
  auto bundle_result = radix_relay::generate_prekey_bundle_announcement(*bridge_, version.c_str());
  return {
    .announcement_json = std::string(bundle_result.announcement_json),
    .signed_pre_key_id = bundle_result.signed_pre_key_id,
    .kyber_pre_key_id = bundle_result.kyber_pre_key_id,
  };
}

auto bridge::generate_empty_bundle_announcement(const std::string &version) const -> std::string
{
  auto bundle_json = radix_relay::generate_empty_bundle_announcement(*bridge_, version.c_str());
  return std::string(bundle_json);
}

auto bridge::assign_contact_alias(const std::string &rdx, const std::string &alias) const -> void
{
  radix_relay::assign_contact_alias(*bridge_, rdx.c_str(), alias.c_str());
}

auto bridge::lookup_contact(const std::string &alias) const -> core::contact_info
{
  auto rust_contact = radix_relay::lookup_contact(*bridge_, alias.c_str());
  return {
    .rdx_fingerprint = std::string(rust_contact.rdx_fingerprint),
    .nostr_pubkey = std::string(rust_contact.nostr_pubkey),
    .user_alias = std::string(rust_contact.user_alias),
    .has_active_session = rust_contact.has_active_session,
  };
}

auto bridge::sign_nostr_event(const std::string &event_json) const -> std::string
{
  auto signed_event = radix_relay::sign_nostr_event(*bridge_, event_json.c_str());
  return std::string(signed_event);
}

auto bridge::start_message_sync(const std::string &relay_url, const std::string &subscription_id) const -> std::string
{
  return std::string(radix_relay::start_message_sync(*bridge_, relay_url.c_str(), subscription_id.c_str()));
}

auto bridge::continue_message_sync(const std::string &relay_url,
  const std::string &subscription_id,
  const std::vector<std::string> &events) const -> std::optional<std::string>
{
  rust::Vec<rust::String> rust_events;
  rust_events.reserve(events.size());
  std::ranges::transform(
    events, std::back_inserter(rust_events), [](const std::string &event) { return rust::String(event); });

  const auto request =
    radix_relay::continue_message_sync(*bridge_, relay_url.c_str(), subscription_id.c_str(), std::move(rust_events));
  if (request.empty()) { return std::nullopt; }
  return std::string(request);
}

auto bridge::perform_key_maintenance() const -> signal::key_maintenance_result
{
  const radix_relay::KeyMaintenanceResult rust_result = radix_relay::perform_key_maintenance(*bridge_);
  return {
    .signed_pre_key_rotated = rust_result.signed_pre_key_rotated,
    .kyber_pre_key_rotated = rust_result.kyber_pre_key_rotated,
    .pre_keys_replenished = rust_result.pre_keys_replenished,
  };
}

auto bridge::get_conversations(bool include_archived) const -> std::vector<conversation>
{
  auto rust_conversations = radix_relay::get_conversations(*bridge_, include_archived);
  std::vector<conversation> result;
  result.reserve(rust_conversations.size());

  std::ranges::transform(rust_conversations, std::back_inserter(result), [](const auto &conv) -> auto {
    return conversation{
      .id = conv.id,
      .rdx_fingerprint = std::string(conv.rdx_fingerprint),
      .last_message_timestamp = conv.last_message_timestamp,
      .unread_count = conv.unread_count,
      .archived = conv.archived,
    };
  });

  return result;
}

auto bridge::get_conversation_messages(const std::string &rdx_fingerprint,
  std::uint32_t limit,
  std::uint32_t offset) const -> std::vector<stored_message>
{
  auto rust_messages = radix_relay::get_conversation_messages(*bridge_, rdx_fingerprint.c_str(), limit, offset);
  std::vector<stored_message> result;
  result.reserve(rust_messages.size());

  std::ranges::transform(rust_messages, std::back_inserter(result), [](const auto &msg) -> auto {
    return stored_message{
      .id = msg.id,
      .conversation_id = msg.conversation_id,
      .direction = static_cast<MessageDirection>(msg.direction),
      .timestamp = msg.timestamp,
      .message_type = static_cast<MessageType>(msg.message_type),
      .content = std::string(msg.content),
      .delivery_status = static_cast<DeliveryStatus>(msg.delivery_status),
      .was_prekey_message = msg.was_prekey_message,
      .session_established = msg.session_established,
    };
  });

  return result;
}

auto bridge::mark_conversation_read(const std::string &rdx_fingerprint) const -> void
{
  radix_relay::mark_conversation_read(*bridge_, rdx_fingerprint.c_str());
}

auto bridge::mark_conversation_read_up_to(const std::string &rdx_fingerprint, std::uint64_t up_to_timestamp) const
  -> void
{
  radix_relay::mark_conversation_read_up_to(*bridge_, rdx_fingerprint.c_str(), up_to_timestamp);
}

auto bridge::delete_message(std::int64_t message_id) const -> void
{
  radix_relay::delete_message(*bridge_, message_id);
}

auto bridge::delete_conversation(const std::string &rdx_fingerprint) const -> void
{
  radix_relay::delete_conversation(*bridge_, rdx_fingerprint.c_str());
}

auto bridge::get_unread_count(const std::string &rdx_fingerprint) const -> std::uint32_t
{
  return radix_relay::get_unread_count(*bridge_, rdx_fingerprint.c_str());
}

}// namespace radix_relay::signal
