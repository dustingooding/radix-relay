#pragma once

#include <algorithm>
#include <concepts/signal_bridge.hpp>
#include <core/contact_info.hpp>
#include <cstddef>
#include <optional>
#include <set>
#include <signal_types/signal_types.hpp>
#include <stdexcept>
#include <string>
#include <vector>

namespace radix_relay_test {

struct test_double_signal_bridge
{
  mutable std::vector<std::string> called_methods;
  std::string fingerprint_to_return = "RDX:test_fingerprint";
  mutable std::vector<radix_relay::core::contact_info> contacts_to_return;
  mutable std::string announcement_json;///< Our newest bundle announcement or withdrawal
  mutable std::set<std::string> relays_with_announcement;
  mutable bool new_bundle_needed = false;
  mutable std::vector<std::string> relays;
  mutable std::vector<std::size_t> fetched_pages;///< Number of events in each page
  mutable std::vector<std::string> synced_relays;
  std::string alias_error;///< Makes assign_contact_alias throw unless empty
  std::string queue_error;///< Makes queue_message throw unless empty
  mutable radix_relay::signal::prepared_messages messages_to_prepare;

  auto get_node_fingerprint() const -> std::string
  {
    called_methods.push_back("get_node_fingerprint");
    return fingerprint_to_return;
  }

  auto list_contacts() const -> std::vector<radix_relay::core::contact_info>
  {
    called_methods.push_back("list_contacts");
    return contacts_to_return;
  }

  auto was_called(const std::string &method) const -> bool
  {
    return std::any_of(called_methods.cbegin(), called_methods.cend(), [&method](const std::string &called) {
      return called == method;
    });
  }

  auto call_count(const std::string &method) const -> size_t
  {
    return static_cast<size_t>(std::count(called_methods.begin(), called_methods.end(), method));
  }

  auto clear_calls() -> void { called_methods.clear(); }

  /// Queued messages get the event IDs "message-1", "message-2" and so on
  auto queue_message(const std::string &peer, const std::vector<uint8_t> & /*bytes*/) const -> void
  {
    called_methods.push_back("queue_message");
    if (not queue_error.empty()) { throw std::runtime_error(queue_error); }
    const auto event_id = "message-" + std::to_string(call_count("queue_message"));
    messages_to_prepare.ready.push_back({ .peer_rdx = peer,
      .event_id = event_id,
      .event_json = R"({"id":")" + event_id + R"(","kind":1059,"tags":[],"content":""})" });
  }

  auto prepare_messages() const -> radix_relay::signal::prepared_messages
  {
    called_methods.push_back("prepare_messages");
    auto prepared = messages_to_prepare;
    messages_to_prepare.failed.clear();
    return prepared;
  }

  auto record_message_accepted(const std::string &event_id) const -> std::optional<std::string>
  {
    called_methods.push_back("record_message_accepted");
    auto &ready = messages_to_prepare.ready;
    const auto message = std::find_if(
      ready.begin(), ready.end(), [&event_id](const auto &candidate) { return candidate.event_id == event_id; });
    if (message == ready.end()) { return std::nullopt; }
    auto peer_rdx = message->peer_rdx;
    ready.erase(message);
    return peer_rdx;
  }

  auto unwrap_message(const std::string & /*event_json*/) const -> std::optional<radix_relay::signal::received_message>
  {
    called_methods.push_back("unwrap_message");
    return message_to_unwrap;
  }

  auto add_contact_and_establish_session_from_base64(const std::string & /*bundle*/,
    const std::string & /*alias*/) const -> std::string
  {
    called_methods.push_back("add_contact_and_establish_session_from_base64");
    return "RDX:new_contact";
  }

  auto generate_prekey_bundle_announcement(const std::string & /*version*/) const -> radix_relay::signal::bundle_info
  {
    called_methods.push_back("generate_prekey_bundle_announcement");
    new_bundle_needed = false;
    relays.clear();
    return { .announcement_json = announce("test_bundle_content"), .signed_pre_key_id = 1, .kyber_pre_key_id = 1 };
  }

  auto generate_empty_bundle_announcement(const std::string & /*version*/) const -> std::string
  {
    called_methods.push_back("generate_empty_bundle_announcement");
    return announce("");
  }

  /// Announcements get the event IDs "announcement-1", "announcement-2" and so on
  auto announce(const std::string &content) const -> std::string
  {
    const auto count =
      call_count("generate_prekey_bundle_announcement") + call_count("generate_empty_bundle_announcement");
    relays_with_announcement.clear();
    announcement_json =
      R"({"id":"announcement-)" + std::to_string(count) + R"(","kind":30078,"tags":[],"content":")" + content + R"("})";
    return announcement_json;
  }

  auto read_bundle_announcement(const std::string & /*event_json*/) const
    -> std::optional<radix_relay::signal::bundle_announcement_t>
  {
    called_methods.push_back("read_bundle_announcement");
    return std::nullopt;
  }

  auto announcement_for_relay(const std::string &relay_url) const -> std::optional<std::string>
  {
    called_methods.push_back("announcement_for_relay");
    if (announcement_json.empty() or relays_with_announcement.contains(relay_url)) { return std::nullopt; }
    return announcement_json;
  }

  auto record_announcement_accepted(const std::string &relay_url, const std::string & /*event_id*/) const -> void
  {
    called_methods.push_back("record_announcement_accepted");
    relays_with_announcement.insert(relay_url);
  }

  auto save_relay(const std::string &relay_url) const -> void { relays.push_back(relay_url); }

  auto forget_relay(const std::string &relay_url) const -> void { std::erase(relays, relay_url); }

  auto saved_relays() const -> const std::vector<std::string> & { return relays; }

  auto needs_new_bundle() const -> bool
  {
    called_methods.push_back("needs_new_bundle");
    return new_bundle_needed;
  }

  auto assign_contact_alias(const std::string & /*rdx*/, const std::string & /*alias*/) const -> void
  {
    called_methods.push_back("assign_contact_alias");
    if (not alias_error.empty()) { throw std::runtime_error(alias_error); }
  }

  auto lookup_contact(const std::string &alias) const -> radix_relay::core::contact_info
  {
    called_methods.push_back("lookup_contact");
    if (not contacts_to_return.empty()) {
      const auto it = std::find_if(contacts_to_return.cbegin(),
        contacts_to_return.cend(),
        [&alias](const auto &contact) { return contact.rdx_fingerprint == alias or contact.user_alias == alias; });
      if (it != contacts_to_return.cend()) { return *it; }
      throw std::runtime_error("Contact not found: " + alias);
    }
    return radix_relay::core::contact_info{
      .rdx_fingerprint = "RDX:test_contact",
      .nostr_pubkey = "npub_test",
      .user_alias = "test_alias",
      .has_active_session = true,
    };
  }

  auto sign_nostr_event(const std::string & /*event_json*/) const -> std::string
  {
    called_methods.push_back("sign_nostr_event");
    return "{}";
  }

  auto start_message_sync(const std::string & /*relay_url*/, const std::string &subscription_id) const -> std::string
  {
    called_methods.push_back("start_message_sync");
    return R"(["REQ",")" + subscription_id + R"(",{"kinds":[1059],"#p":["test_pubkey"]}])";
  }

  /// Asks for older messages until a page is empty
  auto continue_message_sync(const std::string &relay_url,
    const std::string &subscription_id,
    const std::vector<std::string> &events) const -> std::optional<std::string>
  {
    called_methods.push_back("continue_message_sync");
    fetched_pages.push_back(events.size());
    if (events.empty()) {
      synced_relays.push_back(relay_url);
      return std::nullopt;
    }
    return R"(["REQ",")" + subscription_id + R"(",{"kinds":[1059],"#p":["test_pubkey"],"until":1}])";
  }

  auto perform_key_maintenance() const -> radix_relay::signal::key_maintenance_result
  {
    called_methods.push_back("perform_key_maintenance");
    return { .signed_pre_key_rotated = false, .kyber_pre_key_rotated = false, .pre_keys_replenished = false };
  }

  auto get_conversation_messages(const std::string &rdx_fingerprint,
    std::uint32_t limit,
    std::uint32_t /*offset*/) const -> std::vector<radix_relay::signal::stored_message>
  {
    called_methods.push_back("get_conversation_messages");
    std::vector<radix_relay::signal::stored_message> result;
    const auto target_conv_id = conversation_id_for_rdx(rdx_fingerprint);
    std::copy_if(messages_to_return.begin(),
      messages_to_return.end(),
      std::back_inserter(result),
      [target_conv_id](const auto &msg) { return msg.conversation_id == target_conv_id; });
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.timestamp > b.timestamp; });
    if (result.size() > static_cast<size_t>(limit)) { result.resize(limit); }
    return result;
  }

  auto mark_conversation_read(const std::string &rdx_fingerprint) const -> void
  {
    called_methods.push_back("mark_conversation_read");
    marked_read_rdx = rdx_fingerprint;
  }

  auto mark_conversation_read_up_to(const std::string &rdx_fingerprint, std::uint64_t up_to_timestamp) const -> void
  {
    called_methods.push_back("mark_conversation_read_up_to");
    marked_read_rdx = rdx_fingerprint;
    marked_read_up_to_timestamp = up_to_timestamp;
  }

  auto get_unread_count(const std::string & /*rdx_fingerprint*/) const -> std::uint32_t
  {
    called_methods.push_back("get_unread_count");
    return unread_count_to_return;
  }

  auto get_conversations(bool /*include_archived*/) const -> std::vector<radix_relay::signal::conversation>
  {
    called_methods.push_back("get_conversations");
    return conversations_to_return;
  }

  auto delete_message(std::int64_t /*message_id*/) const -> void { called_methods.push_back("delete_message"); }

  auto delete_conversation(const std::string & /*rdx_fingerprint*/) const -> void
  {
    called_methods.push_back("delete_conversation");
  }

  std::optional<radix_relay::signal::received_message> message_to_unwrap;
  mutable std::vector<radix_relay::signal::stored_message> messages_to_return;
  mutable std::vector<radix_relay::signal::conversation> conversations_to_return;
  mutable std::uint32_t unread_count_to_return = 0;
  mutable std::string marked_read_rdx;
  mutable std::uint64_t marked_read_up_to_timestamp = 0;

private:
  static auto conversation_id_for_rdx(const std::string &rdx) -> std::int64_t
  {
    return static_cast<std::int64_t>(std::hash<std::string>{}(rdx) % 1000);
  }
};

static_assert(radix_relay::concepts::signal_bridge<test_double_signal_bridge>);

}// namespace radix_relay_test
