#pragma once

#include <core/contact_info.hpp>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <rust/cxx.h>
#include <signal_bridge_cxx/lib.h>
#include <signal_types/signal_types.hpp>
#include <string>
#include <vector>

namespace radix_relay::signal {

/**
 * @brief C++ wrapper for the Rust Signal Protocol implementation.
 *
 * Provides Signal Protocol operations including encryption/decryption,
 * key management, session establishment, and Nostr integration.
 */
class bridge
{
public:
  /**
   * @brief Constructs a Signal bridge with database path.
   *
   * @param bridge_db Path to Signal Protocol database
   */
  explicit bridge(const std::filesystem::path &bridge_db)
    : bridge_(radix_relay::new_signal_bridge(bridge_db.string().c_str()))
  {}

  /**
   * @brief Constructs a Signal bridge from existing Rust implementation.
   *
   * @param signal_bridge Rust SignalBridge instance
   */
  explicit bridge(rust::Box<SignalBridge> signal_bridge) : bridge_(std::move(signal_bridge)) {}

  bridge(const bridge &) = delete;
  auto operator=(const bridge &) -> bridge & = delete;
  bridge(bridge &&) = default;
  auto operator=(bridge &&) -> bridge & = default;
  ~bridge() = default;

  /**
   * @brief Returns this node's RDX fingerprint.
   *
   * @return Hex-encoded SHA-256 hash of node's identity public key
   */
  [[nodiscard]] auto get_node_fingerprint() const -> std::string;

  /**
   * @brief Lists all known contacts.
   *
   * @return Vector of contact information structs
   */
  [[nodiscard]] auto list_contacts() const -> std::vector<core::contact_info>;

  /**
   * @brief Stores a message until a relay accepts it, also after a restart.
   *
   * @param peer Recipient's RDX fingerprint, alias, or Nostr pubkey
   * @param bytes Plaintext message bytes
   * @throws rust::Error if there is no session with the peer, or if the message is too long
   */
  auto queue_message(const std::string &peer, const std::vector<uint8_t> &bytes) const -> void;

  /**
   * @brief Encrypts queued messages and returns all that no relay has accepted.
   *
   * Must be called again before each attempt to publish. A message that waited for an hour is put into a new event,
   * because its recipient may no longer look for the old one.
   *
   * @return Messages to publish, and messages that can never be sent
   */
  [[nodiscard]] auto prepare_messages() const -> prepared_messages;

  /**
   * @brief Records that a relay has accepted an event.
   *
   * @param event_id ID of any accepted event
   * @return RDX fingerprint of the recipient, or std::nullopt if the event holds no message that was still waiting
   */
  [[nodiscard]] auto record_message_accepted(const std::string &event_id) const -> std::optional<std::string>;

  /**
   * @brief Unwraps and decrypts an incoming gift-wrap event.
   *
   * @param event_json Nostr event JSON
   * @return The message, or std::nullopt if the event holds no new message for this node
   */
  [[nodiscard]] auto unwrap_message(const std::string &event_json) const -> std::optional<received_message>;

  /**
   * @brief Establishes a session from a prekey bundle.
   *
   * @param bundle Base64-encoded prekey bundle
   * @param alias Optional alias for the contact
   * @return RDX fingerprint of the peer
   */
  [[nodiscard]] auto add_contact_and_establish_session_from_base64(const std::string &bundle,
    const std::string &alias) const -> std::string;

  /**
   * @brief Checks a bundle announcement that a relay delivered.
   *
   * Rejects events that are forged or older than the latest one from the same author, even after a restart.
   *
   * @param event_json Complete Nostr event
   * @return What changed for the author's bundle, or std::nullopt if nothing did
   * @throws rust::Error if the event is not genuine
   */
  [[nodiscard]] auto read_bundle_announcement(const std::string &event_json) const
    -> std::optional<bundle_announcement_t>;

  /**
   * @brief Returns our bundle announcement or its withdrawal, unless a relay has accepted it already.
   *
   * @param relay_url URL of the relay
   * @return Nostr event JSON, or std::nullopt if the relay needs nothing
   */
  [[nodiscard]] auto announcement_for_relay(const std::string &relay_url) const -> std::optional<std::string>;

  /**
   * @brief Records that a relay accepted an event from announcement_for_relay().
   *
   * @param relay_url URL of the relay
   * @param event_id ID of the accepted event
   */
  auto record_announcement_accepted(const std::string &relay_url, const std::string &event_id) const -> void;

  /**
   * @brief Checks whether a new bundle must be generated.
   *
   * @return true if the user wants to be found, but the published bundle does not hold our newest keys
   */
  [[nodiscard]] auto needs_new_bundle() const -> bool;

  /**
   * @brief Stores a relay that the user has added, so that the app connects to it at every start.
   *
   * @param relay_url URL of the relay
   */
  auto save_relay(const std::string &relay_url) const -> void;

  /**
   * @brief Removes a stored relay.
   *
   * @param relay_url URL of the relay
   */
  auto forget_relay(const std::string &relay_url) const -> void;

  /**
   * @brief Returns the stored relays.
   *
   * @return Relay URLs in the order in which the user added them
   */
  [[nodiscard]] auto saved_relays() const -> std::vector<std::string>;

  /**
   * @brief Generates a signed prekey bundle announcement.
   *
   * @param version Protocol version string
   * @return Bundle information with announcement JSON and prekey IDs
   */
  [[nodiscard]] auto generate_prekey_bundle_announcement(const std::string &version) const -> bundle_info;

  /**
   * @brief Generates an empty bundle announcement for unpublishing.
   *
   * @param version Protocol version string
   * @return Signed empty bundle announcement JSON
   */
  [[nodiscard]] auto generate_empty_bundle_announcement(const std::string &version) const -> std::string;

  /**
   * @brief Assigns an alias to a contact.
   *
   * @param rdx Contact's RDX fingerprint
   * @param alias User-friendly alias
   */
  auto assign_contact_alias(const std::string &rdx, const std::string &alias) const -> void;

  /**
   * @brief Looks up a contact by RDX fingerprint or alias.
   *
   * @param alias Contact identifier (RDX fingerprint or user alias)
   * @return Contact information
   * @throws std::runtime_error if contact not found
   */
  [[nodiscard]] auto lookup_contact(const std::string &alias) const -> core::contact_info;

  /**
   * @brief Signs a Nostr event with node's private key.
   *
   * @param event_json Unsigned event JSON
   * @return Signed event JSON with id and sig fields
   */
  [[nodiscard]] auto sign_nostr_event(const std::string &event_json) const -> std::string;

  /**
   * @brief Starts to fetch the messages that a relay has stored for this node.
   *
   * @param relay_url URL of the relay
   * @param subscription_id Subscription identifier
   * @return REQ message JSON, which also subscribes to new messages
   */
  [[nodiscard]] auto start_message_sync(const std::string &relay_url, const std::string &subscription_id) const
    -> std::string;

  /**
   * @brief Continues after a relay has delivered the stored events for the last request.
   *
   * @param relay_url URL of the relay
   * @param subscription_id Subscription identifier for the next request
   * @param events JSON of every event that the relay delivered for the last request, after processing them
   * @return REQ message JSON for older messages, or std::nullopt if the relay has delivered everything
   */
  [[nodiscard]] auto continue_message_sync(const std::string &relay_url,
    const std::string &subscription_id,
    const std::vector<std::string> &events) const -> std::optional<std::string>;

  /**
   * @brief Performs periodic key maintenance and rotation.
   *
   * @return Result indicating which keys were rotated
   */
  [[nodiscard]] auto perform_key_maintenance() const -> key_maintenance_result;

  /**
   * @brief Retrieves all conversations ordered by most recent message.
   *
   * @param include_archived Whether to include archived conversations
   * @return Vector of conversations with metadata
   */
  [[nodiscard]] auto get_conversations(bool include_archived) const -> std::vector<conversation>;

  /**
   * @brief Retrieves messages from a conversation with pagination.
   *
   * @param rdx_fingerprint Contact's RDX fingerprint
   * @param limit Maximum number of messages to retrieve
   * @param offset Number of messages to skip (for pagination)
   * @return Vector of stored messages ordered newest first
   */
  [[nodiscard]] auto get_conversation_messages(const std::string &rdx_fingerprint,
    std::uint32_t limit,
    std::uint32_t offset) const -> std::vector<stored_message>;

  /**
   * @brief Marks all messages in a conversation as read.
   *
   * @param rdx_fingerprint Contact's RDX fingerprint
   */
  auto mark_conversation_read(const std::string &rdx_fingerprint) const -> void;

  /**
   * @brief Marks messages as read up to a specific timestamp.
   *
   * This prevents race conditions where new messages arrive after loading history.
   * Only marks messages with timestamp <= up_to_timestamp as read.
   *
   * @param rdx_fingerprint Contact's RDX fingerprint
   * @param up_to_timestamp Messages up to and including this timestamp are marked read
   */
  auto mark_conversation_read_up_to(const std::string &rdx_fingerprint, std::uint64_t up_to_timestamp) const -> void;

  /**
   * @brief Deletes a specific message from history.
   *
   * @param message_id Database ID of the message to delete
   */
  auto delete_message(std::int64_t message_id) const -> void;

  /**
   * @brief Deletes an entire conversation and all its messages.
   *
   * @param rdx_fingerprint Contact's RDX fingerprint
   */
  auto delete_conversation(const std::string &rdx_fingerprint) const -> void;

  /**
   * @brief Gets the number of unread messages in a conversation.
   *
   * @param rdx_fingerprint Contact's RDX fingerprint
   * @return Number of unread messages
   */
  [[nodiscard]] auto get_unread_count(const std::string &rdx_fingerprint) const -> std::uint32_t;

private:
  mutable rust::Box<SignalBridge> bridge_;
};


}// namespace radix_relay::signal
