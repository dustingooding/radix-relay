#pragma once

#include <core/contact_info.hpp>
#include <cstdint>
#include <optional>
#include <signal_types/signal_types.hpp>
#include <string>
#include <vector>

namespace radix_relay::concepts {

/**
 * @brief Concept defining the interface for Signal Protocol cryptographic operations.
 *
 * Types satisfying this concept provide identity management, session establishment,
 * message encryption/decryption, contact management, Nostr event signing, and key maintenance.
 */
template<typename T>
concept signal_bridge = requires(T bridge,
  const std::string &rdx,
  const std::string &alias,
  const std::string &bundle,
  const std::string &version,
  const std::string &content,
  const std::vector<uint8_t> &bytes,
  const std::string &relay_url,
  const std::string &subscription_id,
  const std::vector<std::string> &events) {
  // Identity and session management
  { bridge.get_node_fingerprint() } -> std::convertible_to<std::string>;
  { bridge.list_contacts() } -> std::convertible_to<std::vector<radix_relay::core::contact_info>>;

  // Message encryption/decryption
  { bridge.queue_message(rdx, bytes) } -> std::same_as<void>;
  { bridge.prepare_messages() } -> std::convertible_to<radix_relay::signal::prepared_messages>;
  { bridge.record_message_accepted(content) } -> std::convertible_to<std::optional<std::string>>;
  { bridge.unwrap_message(content) } -> std::convertible_to<std::optional<radix_relay::signal::received_message>>;

  // Session establishment
  { bridge.add_contact_and_establish_session_from_base64(bundle, alias) } -> std::convertible_to<std::string>;

  // Bundle generation
  { bridge.generate_prekey_bundle_announcement(version) } -> std::convertible_to<radix_relay::signal::bundle_info>;
  { bridge.generate_empty_bundle_announcement(version) } -> std::convertible_to<std::string>;
  { bridge.announcement_for_relay(relay_url) } -> std::convertible_to<std::optional<std::string>>;
  { bridge.record_announcement_accepted(relay_url, content) } -> std::same_as<void>;
  { bridge.needs_new_bundle() } -> std::convertible_to<bool>;

  // Relays that the user has added
  { bridge.save_relay(relay_url) } -> std::same_as<void>;
  { bridge.forget_relay(relay_url) } -> std::same_as<void>;
  { bridge.saved_relays() } -> std::convertible_to<std::vector<std::string>>;

  // Bundles of others
  {
    bridge.read_bundle_announcement(content)
  } -> std::convertible_to<std::optional<radix_relay::signal::bundle_announcement_t>>;

  // Contact management
  { bridge.assign_contact_alias(rdx, alias) } -> std::same_as<void>;
  { bridge.lookup_contact(alias) } -> std::convertible_to<radix_relay::core::contact_info>;

  // Nostr signing
  { bridge.sign_nostr_event(content) } -> std::convertible_to<std::string>;

  // Nostr subscription
  { bridge.start_message_sync(relay_url, subscription_id) } -> std::convertible_to<std::string>;
  {
    bridge.continue_message_sync(relay_url, subscription_id, events)
  } -> std::convertible_to<std::optional<std::string>>;

  // Key maintenance
  { bridge.perform_key_maintenance() } -> std::convertible_to<radix_relay::signal::key_maintenance_result>;
};

}// namespace radix_relay::concepts
