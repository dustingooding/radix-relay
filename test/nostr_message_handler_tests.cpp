#include "test_doubles/unwrap_message.hpp"
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <nostr/message_handler.hpp>
#include <platform/time_utils.hpp>
#include <signal/signal_bridge.hpp>
#include <tuple>

TEST_CASE("message_handler handles incoming gift_wrap", "[message_handler]")
{
  const std::string alice_path = "/tmp/nostr_handler_pure_alice.db";
  const std::string bob_path = "/tmp/nostr_handler_pure_bob.db";

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);

  {
    auto alice_bridge = std::make_shared<radix_relay::signal::bridge>(alice_path);
    auto bob_bridge = std::make_shared<radix_relay::signal::bridge>(bob_path);

    auto alice_bundle_info = alice_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto alice_event_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
    const std::string alice_bundle_base64 = alice_event_json["content"].get<std::string>();
    std::ignore = bob_bridge->add_contact_and_establish_session_from_base64(alice_bundle_base64, "alice");

    auto bob_bundle_info = bob_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto bob_event_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
    const std::string bob_bundle_base64 = bob_event_json["content"].get<std::string>();
    auto bob_rdx = alice_bridge->add_contact_and_establish_session_from_base64(bob_bundle_base64, "bob");

    const std::string plaintext = "Hello Bob!";
    const std::vector<uint8_t> message_bytes(plaintext.begin(), plaintext.end());
    const auto before_sending = radix_relay::platform::current_timestamp_ms();
    const radix_relay::nostr::events::incoming::gift_wrap event{ alice_bridge->wrap_message(bob_rdx, message_bytes) };

    radix_relay::nostr::message_handler<radix_relay::signal::bridge> handler(bob_bridge);
    auto result = handler.handle(event);

    REQUIRE(result.has_value());
    if (result.has_value()) {
      CHECK(result->sender_rdx == alice_bridge->get_node_fingerprint());
      CHECK(result->sender_alias == "alice");
      CHECK(result->content == plaintext);
      CHECK(result->timestamp >= before_sending);
      CHECK(result->timestamp <= radix_relay::platform::current_timestamp_ms());
    }
  }

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);
}

TEST_CASE("message_handler reports what a bundle announcement changes", "[message_handler][bundles]")
{
  using bundle_received_t = radix_relay::core::events::bundle_announcement_received;
  using bundle_removed_t = radix_relay::core::events::bundle_announcement_removed;

  const std::string alice_path = "/tmp/nostr_handler_bundle_alice.db";
  const std::string bob_path = "/tmp/nostr_handler_bundle_bob.db";
  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);

  {
    auto alice_bridge = std::make_shared<radix_relay::signal::bridge>(alice_path);
    auto bob_bridge = std::make_shared<radix_relay::signal::bridge>(bob_path);
    const radix_relay::nostr::message_handler<radix_relay::signal::bridge> handler(bob_bridge);
    const auto handle = [&handler](const std::string &event_json) {
      return handler.handle(radix_relay::nostr::events::incoming::bundle_announcement{ event_json });
    };

    const auto published = alice_bridge->generate_prekey_bundle_announcement("0.6.0").announcement_json;
    const auto published_json = nlohmann::json::parse(published);

    const auto received = handle(published);
    REQUIRE(received.has_value());
    if (received.has_value()) {
      REQUIRE(std::holds_alternative<bundle_received_t>(*received));
      const auto &bundle = std::get<bundle_received_t>(*received);
      CHECK(bundle.pubkey == published_json["pubkey"].get<std::string>());
      CHECK(bundle.rdx_fingerprint == alice_bridge->get_node_fingerprint());
      CHECK(bundle.bundle_content == published_json["content"].get<std::string>());
      CHECK(bundle.event_id == published_json["id"].get<std::string>());
    }
    CHECK(bob_bridge->list_contacts().empty());

    auto forged_withdrawal = published_json;
    forged_withdrawal["content"] = "";
    CHECK_THROWS(handle(forged_withdrawal.dump()));

    const auto removed = handle(alice_bridge->generate_empty_bundle_announcement("0.6.0"));
    REQUIRE(removed.has_value());
    if (removed.has_value()) {
      REQUIRE(std::holds_alternative<bundle_removed_t>(*removed));
      CHECK(std::get<bundle_removed_t>(*removed).pubkey == published_json["pubkey"].get<std::string>());
    }

    CHECK_FALSE(handle(published).has_value());
    CHECK_FALSE(handle(bob_bridge->generate_prekey_bundle_announcement("0.6.0").announcement_json).has_value());
  }

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);
}

TEST_CASE("message_handler handles send command", "[message_handler]")
{
  const std::string alice_path = "/tmp/nostr_handler_send_alice.db";
  const std::string bob_path = "/tmp/nostr_handler_send_bob.db";

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);

  {
    auto alice_bridge = std::make_shared<radix_relay::signal::bridge>(alice_path);
    auto bob_bridge = std::make_shared<radix_relay::signal::bridge>(bob_path);

    auto bob_bundle_info = bob_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto bob_event_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
    const std::string bob_bundle_base64 = bob_event_json["content"].get<std::string>();

    auto bob_rdx = alice_bridge->add_contact_and_establish_session_from_base64(bob_bundle_base64, "bob");

    const std::string plaintext = "Hello Bob!";

    radix_relay::nostr::message_handler<radix_relay::signal::bridge> handler(alice_bridge);
    auto [event_id, bytes] = handler.handle(radix_relay::core::events::send{ .peer = bob_rdx, .message = plaintext });

    CHECK_FALSE(event_id.empty());

    std::string json_str;
    json_str.reserve(bytes.size());
    std::ranges::transform(
      bytes, std::back_inserter(json_str), [](std::byte byte) -> char { return std::bit_cast<char>(byte); });
    auto parsed = nlohmann::json::parse(json_str);

    CHECK(parsed.is_array());
    REQUIRE(parsed.size() == 2);
    CHECK(parsed[0] == "EVENT");
    CHECK(parsed[1].contains("kind"));
    CHECK(parsed[1]["kind"] == 1059);
    CHECK(parsed[1].contains("content"));
    CHECK_FALSE(parsed[1]["content"].get<std::string>().empty());
    CHECK(parsed[1].contains("tags"));

    CHECK(parsed[1]["tags"] == nlohmann::json::array({ nlohmann::json::array({ "p", bob_event_json["pubkey"] }) }));
  }

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);
}

TEST_CASE("message_handler handles publish_identity command", "[message_handler]")
{
  const std::string alice_path = "/tmp/nostr_handler_publish_alice.db";
  std::filesystem::remove(alice_path);

  {
    auto alice_bridge = std::make_shared<radix_relay::signal::bridge>(alice_path);

    radix_relay::nostr::message_handler<radix_relay::signal::bridge> handler(alice_bridge);
    auto result = handler.handle(radix_relay::core::events::publish_identity{});

    CHECK_FALSE(result.event_id.empty());

    std::string json_str;
    json_str.reserve(result.bytes.size());
    std::ranges::transform(
      result.bytes, std::back_inserter(json_str), [](std::byte byte) -> char { return std::bit_cast<char>(byte); });
    auto parsed = nlohmann::json::parse(json_str);

    CHECK(parsed.is_array());
    REQUIRE(parsed.size() == 2);
    CHECK(parsed[0] == "EVENT");
    CHECK(parsed[1].contains("kind"));
    CHECK(parsed[1]["kind"] == 30078);
    CHECK(parsed[1].contains("content"));
    CHECK_FALSE(parsed[1]["content"].get<std::string>().empty());
  }

  std::filesystem::remove(alice_path);
}

TEST_CASE("message_handler handles establish_session command", "[message_handler]")
{
  const std::string alice_path = "/tmp/nostr_handler_establish_alice.db";
  const std::string bob_path = "/tmp/nostr_handler_establish_bob.db";

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);

  {
    auto alice_bridge = std::make_shared<radix_relay::signal::bridge>(alice_path);
    auto bob_bridge = std::make_shared<radix_relay::signal::bridge>(bob_path);

    auto alice_bundle_info = alice_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto alice_event_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
    const std::string alice_bundle_base64 = alice_event_json["content"].get<std::string>();

    radix_relay::nostr::message_handler<radix_relay::signal::bridge> handler(bob_bridge);
    auto result = handler.handle(radix_relay::core::events::establish_session{ .bundle_data = alice_bundle_base64 });

    REQUIRE(result.has_value());
    if (result.has_value()) {
      CHECK(result->peer_rdx.starts_with("RDX:"));
      CHECK(result->peer_rdx.length() == 68);
    }
  }

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);
}

TEST_CASE("message_handler handles trust command", "[message_handler]")
{
  const std::string alice_path = "/tmp/nostr_handler_trust_alice.db";
  const std::string bob_path = "/tmp/nostr_handler_trust_bob.db";

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);

  {
    auto alice_bridge = std::make_shared<radix_relay::signal::bridge>(alice_path);
    auto bob_bridge = std::make_shared<radix_relay::signal::bridge>(bob_path);

    auto bob_bundle_info = bob_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto bob_event_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
    const std::string bob_bundle_base64 = bob_event_json["content"].template get<std::string>();

    auto bob_rdx = alice_bridge->add_contact_and_establish_session_from_base64(bob_bundle_base64, "");

    const std::string alias = "bob_alias";

    radix_relay::nostr::message_handler<radix_relay::signal::bridge> handler(alice_bridge);
    handler.handle(radix_relay::core::events::trust{ .peer = bob_rdx, .alias = alias });

    auto contact = alice_bridge->lookup_contact(alias);
    CHECK(contact.rdx_fingerprint == bob_rdx);
    CHECK(contact.user_alias == alias);
  }

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);
}

TEST_CASE("message_handler does not ask for a new bundle after a first message", "[message_handler][republishing]")
{
  const std::string alice_path = "/tmp/nostr_handler_republish_alice.db";
  const std::string bob_path = "/tmp/nostr_handler_republish_bob.db";

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);

  {
    auto alice_bridge = std::make_shared<radix_relay::signal::bridge>(alice_path);
    auto bob_bridge = std::make_shared<radix_relay::signal::bridge>(bob_path);

    auto alice_bundle_info = alice_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto alice_event_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
    const std::string alice_bundle_base64 = alice_event_json["content"].get<std::string>();
    std::ignore = bob_bridge->add_contact_and_establish_session_from_base64(alice_bundle_base64, "alice");

    auto bob_bundle_info = bob_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto bob_event_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
    const std::string bob_bundle_base64 = bob_event_json["content"].get<std::string>();
    auto bob_rdx = alice_bridge->add_contact_and_establish_session_from_base64(bob_bundle_base64, "bob");

    const std::string plaintext = "Hello Bob! This should consume your pre-key.";
    const std::vector<uint8_t> message_bytes(plaintext.begin(), plaintext.end());
    const auto before_sending = radix_relay::platform::current_timestamp_ms();
    const radix_relay::nostr::events::incoming::gift_wrap event{ alice_bridge->wrap_message(bob_rdx, message_bytes) };

    radix_relay::nostr::message_handler<radix_relay::signal::bridge> handler(bob_bridge);
    auto result = handler.handle(event);

    REQUIRE(result.has_value());
    if (result.has_value()) {
      CHECK(result->sender_rdx == alice_bridge->get_node_fingerprint());
      CHECK(result->sender_alias == "alice");
      CHECK(result->content == plaintext);
      CHECK(result->timestamp >= before_sending);
      CHECK(result->timestamp <= radix_relay::platform::current_timestamp_ms());
      CHECK_FALSE(result->should_republish_bundle);
    }
  }

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);
}

TEST_CASE("message_handler handles gift_wrap from unknown sender", "[message_handler][x3dh][unknown-sender]")
{
  const std::string alice_path = "/tmp/nostr_handler_unknown_alice.db";
  const std::string bob_path = "/tmp/nostr_handler_unknown_bob.db";

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);

  {
    auto alice_bridge = std::make_shared<radix_relay::signal::bridge>(alice_path);
    auto bob_bridge = std::make_shared<radix_relay::signal::bridge>(bob_path);

    // Alice publishes her bundle
    auto alice_bundle_info = alice_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto alice_event_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
    const std::string alice_bundle_base64 = alice_event_json["content"].get<std::string>();

    // Bob gets Alice's bundle and establishes session
    auto alice_rdx = bob_bridge->add_contact_and_establish_session_from_base64(alice_bundle_base64, "Alice");

    // Bob encrypts a message to Alice
    const std::string plaintext = "Hello Alice! I'm Bob from the future.";
    const std::vector<uint8_t> message_bytes(plaintext.begin(), plaintext.end());
    const auto before_sending = radix_relay::platform::current_timestamp_ms();
    const radix_relay::nostr::events::incoming::gift_wrap event{ bob_bridge->wrap_message(alice_rdx, message_bytes) };

    auto bob_bundle_info = bob_bridge->generate_prekey_bundle_announcement("test-0.1.0");
    auto bob_event_json = nlohmann::json::parse(bob_bundle_info.announcement_json);

    // Extract Bob's pubkey from his event
    const std::string bob_nostr_pubkey = bob_event_json["pubkey"].get<std::string>();

    // CRITICAL: Alice has NEVER seen Bob before - no contact, no session
    auto alice_contacts_before = alice_bridge->list_contacts();
    auto contacts_before_count = alice_contacts_before.size();

    // Alice handles the message from unknown sender Bob
    radix_relay::nostr::message_handler<radix_relay::signal::bridge> handler(alice_bridge);
    auto result = handler.handle(event);

    // Assert: Message was successfully decrypted
    REQUIRE(result.has_value());
    if (result.has_value()) {
      CHECK(result->content == plaintext);
      CHECK(result->timestamp >= before_sending);
      CHECK(result->timestamp <= radix_relay::platform::current_timestamp_ms());
      CHECK_FALSE(result->should_republish_bundle);

      // Assert: Bob is now in Alice's contacts
      auto alice_contacts_after = alice_bridge->list_contacts();
      CHECK(alice_contacts_after.size() == contacts_before_count + 1);

      // Assert: Contact info is correct
      CHECK(result->sender_alias.starts_with("Unknown-"));

      // Verify Bob's contact was created correctly
      auto bob_contact = alice_bridge->lookup_contact(bob_nostr_pubkey);
      CHECK(bob_contact.nostr_pubkey == bob_nostr_pubkey);
      CHECK(bob_contact.user_alias.starts_with("Unknown-"));
      CHECK(bob_contact.has_active_session);

      // Assert: Alice can now send a reply to Bob
      const std::string response = "Hi Bob! Nice to hear from you.";
      const std::vector<uint8_t> response_bytes(response.begin(), response.end());
      auto response_encrypted = alice_bridge->wrap_message(bob_contact.rdx_fingerprint, response_bytes);
      CHECK(!response_encrypted.empty());

      // Bob can decrypt Alice's response
      auto bob_result = radix_relay_test::unwrap_message(*bob_bridge, response_encrypted);
      std::string bob_decrypted(bob_result.plaintext.begin(), bob_result.plaintext.end());
      CHECK(bob_decrypted == response);
    }
  }

  std::filesystem::remove(alice_path);
  std::filesystem::remove(bob_path);
}
