#pragma once

#include <cstdint>
#include <signal_bridge_cxx/lib.h>
#include <string>
#include <variant>
#include <vector>

namespace radix_relay::signal {

// Re-export CXX-generated enums for convenience
using MessageDirection = radix_relay::MessageDirection;
using MessageType = radix_relay::MessageType;
using DeliveryStatus = radix_relay::DeliveryStatus;

/**
 * @brief Result of performing key maintenance operations.
 */
struct key_maintenance_result
{
  bool signed_pre_key_rotated;///< Whether the signed prekey was rotated
  bool kyber_pre_key_rotated;///< Whether the Kyber PQ prekey was rotated
  bool pre_keys_replenished;///< Whether one-time prekeys were replenished
};

/**
 * @brief A message unwrapped from a Nostr event.
 */
struct received_message
{
  std::string sender_rdx;///< RDX fingerprint of the proven sender
  std::vector<uint8_t> plaintext;///< Decrypted message content
  std::uint64_t timestamp{};///< When the sender sent it (milliseconds since epoch)
  bool should_republish_bundle{};///< Whether the sender used a bundle that works only once
};

/**
 * @brief A message that must be published, because no relay has accepted it yet.
 */
struct outgoing_message
{
  std::string peer_rdx;///< RDX fingerprint of the recipient
  std::string event_id;///< ID of the Nostr event that holds the message
  std::string event_json;///< Complete Nostr event
};

/**
 * @brief A message that can never be sent.
 */
struct failed_message
{
  std::string peer_rdx;///< RDX fingerprint of the recipient, empty if the message was deleted meanwhile
  std::string reason;///< Why it cannot be sent
};

/**
 * @brief State of all messages that were waiting to be sent.
 */
struct prepared_messages
{
  std::vector<outgoing_message> ready;///< Messages to publish, oldest first
  std::vector<failed_message> failed;///< Messages that were given up just now
};

/**
 * @brief Information about a generated prekey bundle.
 */
struct bundle_info
{
  std::string announcement_json;///< JSON-formatted bundle announcement
  std::uint32_t signed_pre_key_id{};///< Signed prekey ID included in bundle
  std::uint32_t kyber_pre_key_id{};///< Kyber PQ prekey ID included in bundle
};

/**
 * @brief A genuine bundle that a peer currently publishes.
 */
struct published_bundle
{
  std::string nostr_pubkey;///< Nostr public key of the owner, who also published it
  std::string rdx_fingerprint;///< RDX fingerprint of the owner
  std::string bundle_base64;///< Base64-encoded prekey bundle
  std::string event_id;///< ID of the Nostr event that announced it
};

/**
 * @brief Notice that a peer no longer publishes a usable bundle.
 */
struct removed_bundle
{
  std::string nostr_pubkey;///< Nostr public key of the peer
};

using bundle_announcement_t = std::variant<published_bundle, removed_bundle>;

/**
 * @brief A stored message from history.
 */
struct stored_message
{
  std::int64_t id{};///< Database ID of the message
  std::int64_t conversation_id{};///< ID of the conversation this message belongs to
  MessageDirection direction;///< Message direction (Incoming or Outgoing)
  std::uint64_t timestamp{};///< Message timestamp (milliseconds since epoch)
  MessageType message_type;///< Message type (Text, BundleAnnouncement, or System)
  std::string content;///< Message content (plaintext, DB encrypted by SQLCipher)
  DeliveryStatus delivery_status;///< Delivery status for outgoing messages
  bool was_prekey_message{};///< Whether this was a PreKey message
  bool session_established{};///< Whether session was established with this message
};

/**
 * @brief A conversation/thread with a contact.
 */
struct conversation
{
  std::int64_t id{};///< Database ID of the conversation
  std::string rdx_fingerprint;///< Contact's RDX fingerprint
  std::uint64_t last_message_timestamp{};///< Timestamp of most recent message
  std::uint32_t unread_count{};///< Number of unread messages
  bool archived{};///< Whether conversation is archived
};

}// namespace radix_relay::signal
