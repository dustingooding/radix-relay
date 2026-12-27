#include "test_doubles/unwrap_message.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <platform/env_utils.hpp>
#include <signal/signal_bridge.hpp>
#include <thread>
#include <tuple>

namespace {
constexpr std::uint32_t message_limit = 10;
constexpr std::uint32_t page_size = 5;
constexpr auto timestamp_gap = std::chrono::milliseconds(10);
}// namespace

TEST_CASE("signal::bridge basic functionality", "[signal][wrapper]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto db_path = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                  / ("test_wrapper_" + std::to_string(timestamp) + ".db"))
                   .string();

  SECTION("Wrapper can be constructed from db path")
  {
    {
      auto wrapper = radix_relay::signal::bridge(db_path);
      auto fingerprint = wrapper.get_node_fingerprint();

      CHECK(fingerprint.starts_with("RDX:"));
      CHECK(fingerprint.length() == 68);
    }
    std::filesystem::remove(db_path);
  }

  SECTION("Wrapper can be constructed from shared_ptr with db path")
  {
    {
      auto wrapper = std::make_shared<radix_relay::signal::bridge>(db_path);
      auto fingerprint = wrapper->get_node_fingerprint();

      CHECK(fingerprint.starts_with("RDX:"));
      CHECK(fingerprint.length() == 68);
    }
    std::filesystem::remove(db_path);
  }
}

TEST_CASE("signal::bridge contact management", "[signal][wrapper][contacts]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto alice_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                   / ("test_wrapper_alice_" + std::to_string(timestamp) + ".db"))
                    .string();
  auto bob_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                 / ("test_wrapper_bob_" + std::to_string(timestamp) + ".db"))
                  .string();

  SECTION("list_contacts returns empty for fresh identity")
  {
    {
      auto wrapper = radix_relay::signal::bridge(alice_db);
      auto contacts = wrapper.list_contacts();

      CHECK(contacts.empty());
    }
    std::filesystem::remove(alice_db);
  }

  SECTION("Extract RDX from bundle without establishing session")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();

      auto extracted_rdx = alice->extract_rdx_from_bundle_base64(bob_bundle_base64);

      CHECK(extracted_rdx.starts_with("RDX:"));
      CHECK(extracted_rdx.length() == 68);

      auto contacts = alice->list_contacts();
      CHECK(contacts.empty());

      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "bob");

      CHECK(extracted_rdx == bob_rdx);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }

  SECTION("Session establishment and contact listing")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();

      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "bob");

      auto contacts = alice->list_contacts();
      REQUIRE(contacts.size() == 1);
      CHECK(contacts[0].rdx_fingerprint == bob_rdx);
      CHECK(contacts[0].user_alias == "bob");
      CHECK(contacts[0].has_active_session);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }
}

TEST_CASE("signal::bridge encryption/decryption", "[signal][wrapper][encryption]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto alice_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                   / ("test_wrapper_encrypt_alice_" + std::to_string(timestamp) + ".db"))
                    .string();
  auto bob_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                 / ("test_wrapper_encrypt_bob_" + std::to_string(timestamp) + ".db"))
                  .string();

  SECTION("Encrypt and decrypt message through wrapper")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "");

      auto alice_bundle_info = alice->generate_prekey_bundle_announcement("test-0.1.0");
      auto alice_bundle_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
      auto alice_bundle_base64 = alice_bundle_json["content"].template get<std::string>();
      auto alice_rdx = bob->add_contact_and_establish_session_from_base64(alice_bundle_base64, "");

      const std::string plaintext = "Hello Bob!";
      const std::vector<uint8_t> message_bytes(plaintext.begin(), plaintext.end());

      auto encrypted = alice->wrap_message(bob_rdx, message_bytes);
      auto [sender_rdx, decrypted, sent_at, should_republish] = radix_relay_test::unwrap_message(*bob, encrypted);
      CHECK(sender_rdx == alice_rdx);

      std::string decrypted_str(decrypted.begin(), decrypted.end());
      CHECK(decrypted_str == plaintext);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }
}

TEST_CASE("signal::bridge alias management", "[signal][wrapper][alias]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto alice_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                   / ("test_wrapper_alias_alice_" + std::to_string(timestamp) + ".db"))
                    .string();
  auto bob_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                 / ("test_wrapper_alias_bob_" + std::to_string(timestamp) + ".db"))
                  .string();

  SECTION("Assign and lookup contact alias")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "");

      const std::string alias = "BobTheBuilder";
      alice->assign_contact_alias(bob_rdx, alias);

      auto contact = alice->lookup_contact(alias);
      CHECK(contact.rdx_fingerprint == bob_rdx);
      CHECK(contact.user_alias == alias);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }
}

TEST_CASE("signal::bridge generate_empty_bundle_announcement creates valid empty event", "[signal][wrapper][bundle]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto db_path = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                  / ("test_empty_bundle_" + std::to_string(timestamp) + ".db"))
                   .string();

  {
    auto wrapper = radix_relay::signal::bridge(db_path);
    auto announcement_json = wrapper.generate_empty_bundle_announcement("0.4.0");
    auto event = nlohmann::json::parse(announcement_json);

    CHECK(event["kind"].template get<int>() == 30078);
    CHECK(event["content"].template get<std::string>().empty());

    const auto tags = event["tags"];
    bool found_d_tag = false;
    bool found_version_tag = false;
    bool found_rdx_tag = false;

    for (const auto &tag : tags) {
      if (tag[0] == "d") {
        found_d_tag = true;
        CHECK(tag[1] == "radix_prekey_bundle_v1");
      } else if (tag[0] == "radix_version") {
        found_version_tag = true;
        CHECK(tag[1] == "0.4.0");
      } else if (tag[0] == "rdx") {
        found_rdx_tag = true;
      }
    }

    CHECK(found_d_tag);
    CHECK(found_version_tag);
    CHECK_FALSE(found_rdx_tag);
  }
  std::filesystem::remove(db_path);
}

TEST_CASE("signal::bridge unwrap_message leaves the published bundle usable", "[signal][wrapper][encryption]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto alice_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                   / ("test_wrapper_metadata_alice_" + std::to_string(timestamp) + ".db"))
                    .string();
  auto bob_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                 / ("test_wrapper_metadata_bob_" + std::to_string(timestamp) + ".db"))
                  .string();

  SECTION("First message does not ask for a new bundle")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "bob");

      auto alice_bundle_info = alice->generate_prekey_bundle_announcement("test-0.1.0");
      auto alice_bundle_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
      auto alice_bundle_base64 = alice_bundle_json["content"].template get<std::string>();
      std::ignore = bob->add_contact_and_establish_session_from_base64(alice_bundle_base64, "alice");

      const std::string plaintext = "Hello Bob!";
      const std::vector<uint8_t> message_bytes(plaintext.begin(), plaintext.end());

      auto encrypted = alice->wrap_message(bob_rdx, message_bytes);
      auto result = radix_relay_test::unwrap_message(*bob, encrypted);

      std::string decrypted_str(result.plaintext.begin(), result.plaintext.end());
      CHECK(decrypted_str == plaintext);
      CHECK(result.sender_rdx == alice->get_node_fingerprint());
      CHECK_FALSE(result.should_republish_bundle);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }
}

TEST_CASE("signal::bridge key maintenance", "[signal][wrapper][maintenance]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto db_path = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                  / ("test_maintenance_" + std::to_string(timestamp) + ".db"))
                   .string();

  SECTION("perform_key_maintenance returns correct flags")
  {
    {
      auto wrapper = radix_relay::signal::bridge(db_path);

      // First call - bridge initializes with 100 pre-keys (>= 50 MIN_PRE_KEY_COUNT)
      // and fresh signed/kyber keys, so no action is needed
      auto result = wrapper.perform_key_maintenance();
      CHECK_FALSE(result.signed_pre_key_rotated);
      CHECK_FALSE(result.kyber_pre_key_rotated);
      CHECK_FALSE(result.pre_keys_replenished);

      // Second call should also not need any action
      auto result2 = wrapper.perform_key_maintenance();
      CHECK_FALSE(result2.signed_pre_key_rotated);
      CHECK_FALSE(result2.kyber_pre_key_rotated);
      CHECK_FALSE(result2.pre_keys_replenished);
    }
    std::filesystem::remove(db_path);
  }
}

TEST_CASE("signal::bridge lets several people open sessions from one bundle", "[signal][wrapper][bundle]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const auto db_path = [timestamp](const std::string &name) -> std::string {
    return (std::filesystem::path(radix_relay::platform::get_temp_directory())
            / ("test_shared_bundle_" + name + "_" + std::to_string(timestamp) + ".db"))
      .string();
  };

  {
    const auto bob = std::make_shared<radix_relay::signal::bridge>(db_path("bob"));
    const auto announcement =
      nlohmann::json::parse(bob->generate_prekey_bundle_announcement("test-0.1.0").announcement_json);
    const auto bundle = announcement["content"].get<std::string>();

    for (const std::string sender_name : { "alice", "carol" }) {
      const auto sender = std::make_shared<radix_relay::signal::bridge>(db_path(sender_name));
      const auto bob_rdx = sender->add_contact_and_establish_session_from_base64(bundle, "bob");
      const std::string greeting = "Hello from " + sender_name;

      const auto received = radix_relay_test::unwrap_message(
        *bob, sender->wrap_message(bob_rdx, std::vector<uint8_t>(greeting.begin(), greeting.end())));

      CHECK(received.sender_rdx == sender->get_node_fingerprint());
      CHECK(std::string(received.plaintext.begin(), received.plaintext.end()) == greeting);
      CHECK_FALSE(received.should_republish_bundle);
    }
  }

  for (const std::string name : { "alice", "bob", "carol" }) { std::filesystem::remove(db_path(name)); }
}

TEST_CASE("signal::bridge X3DH initial message from unknown sender", "[signal][wrapper][x3dh][unknown-sender]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto alice_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                   / ("test_x3dh_alice_" + std::to_string(timestamp) + ".db"))
                    .string();
  auto bob_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                 / ("test_x3dh_bob_" + std::to_string(timestamp) + ".db"))
                  .string();

  SECTION("Alice can decrypt message from unknown sender Bob without pre-establishing session")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      // Alice publishes her bundle
      auto alice_bundle_info = alice->generate_prekey_bundle_announcement("test-0.1.0");
      auto alice_bundle_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
      auto alice_bundle_base64 = alice_bundle_json["content"].template get<std::string>();

      // Bob retrieves Alice's bundle and establishes session (adds contact)
      auto alice_rdx = bob->add_contact_and_establish_session_from_base64(alice_bundle_base64, "Alice");

      // Bob encrypts a message to Alice
      const std::string plaintext = "Hello Alice! I'm Bob.";
      const std::vector<uint8_t> message_bytes(plaintext.begin(), plaintext.end());
      auto encrypted = bob->wrap_message(alice_rdx, message_bytes);

      // CRITICAL: Alice has NEVER seen Bob before - no contact, no session
      // Alice has no contacts except potentially herself
      auto alice_contacts_before = alice->list_contacts();
      auto contacts_before_count = alice_contacts_before.size();

      // Alice receives an event whose sender she has never seen
      // unwrap_message will:
      // 1. Detect this is a PreKeySignalMessage (initial message)
      // 2. Verify that Bob's Signal identity owns the Nostr key it names
      // 3. Establish the session during decryption
      // 4. Automatically create a contact for Bob
      // 5. Return the plaintext
      auto result = radix_relay_test::unwrap_message(*alice, encrypted);

      // Assert: Message decrypts successfully
      std::string decrypted_str(result.plaintext.begin(), result.plaintext.end());
      CHECK(decrypted_str == plaintext);

      // Assert: Pre-key was consumed (should republish bundle)
      CHECK_FALSE(result.should_republish_bundle);

      // Assert: Bob is now in Alice's contacts (one more than before)
      auto alice_contacts_after = alice->list_contacts();
      CHECK(alice_contacts_after.size() == contacts_before_count + 1);

      // Get Bob's actual RDX to verify
      auto bob_rdx = bob->get_node_fingerprint();

      // Find Bob in the contact list (filter out any existing contacts like Alice herself)
      auto bob_it = std::ranges::find_if(
        alice_contacts_after, [&bob_rdx](const auto &contact) { return contact.rdx_fingerprint == bob_rdx; });

      CHECK(bob_it != alice_contacts_after.end());
      auto bob_contact = *bob_it;
      CHECK(bob_contact.user_alias.starts_with("Unknown-"));
      CHECK(bob_contact.has_active_session);

      // Assert: Alice can now reply to Bob using his RDX fingerprint
      const std::string response = "Hi Bob! Nice to meet you.";
      const std::vector<uint8_t> response_bytes(response.begin(), response.end());
      auto response_encrypted = alice->wrap_message(bob_contact.rdx_fingerprint, response_bytes);

      // Bob can decrypt Alice's response
      auto bob_result = radix_relay_test::unwrap_message(*bob, response_encrypted);
      std::string bob_decrypted(bob_result.plaintext.begin(), bob_result.plaintext.end());
      CHECK(bob_decrypted == response);

      // Assert: Bidirectional session is established
      // Both parties can now send messages without bundle republishing
      const std::string second_msg = "How are you?";
      const std::vector<uint8_t> second_bytes(second_msg.begin(), second_msg.end());
      auto second_encrypted = bob->wrap_message(alice_rdx, second_bytes);
      auto second_result = radix_relay_test::unwrap_message(*alice, second_encrypted);

      std::string second_decrypted(second_result.plaintext.begin(), second_result.plaintext.end());
      CHECK(second_decrypted == second_msg);

      // Pre-key should NOT be consumed on subsequent messages
      CHECK_FALSE(second_result.should_republish_bundle);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }
}

TEST_CASE("signal::bridge message history storage", "[signal][wrapper][message-history]")
{
  auto timestamp =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto alice_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                   / ("test_history_alice_" + std::to_string(timestamp) + ".db"))
                    .string();
  auto bob_db = (std::filesystem::path(radix_relay::platform::get_temp_directory())
                 / ("test_history_bob_" + std::to_string(timestamp) + ".db"))
                  .string();

  SECTION("Messages are automatically stored during encrypt/decrypt")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "Bob");

      auto alice_bundle_info = alice->generate_prekey_bundle_announcement("test-0.1.0");
      auto alice_bundle_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
      auto alice_bundle_base64 = alice_bundle_json["content"].template get<std::string>();
      auto alice_rdx = bob->add_contact_and_establish_session_from_base64(alice_bundle_base64, "Alice");

      const std::string plaintext = "Hello Bob!";
      const std::vector<uint8_t> message_bytes(plaintext.begin(), plaintext.end());

      auto encrypted = alice->wrap_message(bob_rdx, message_bytes);
      auto result = radix_relay_test::unwrap_message(*bob, encrypted);
      CHECK(result.plaintext == message_bytes);

      auto alice_messages = alice->get_conversation_messages(bob_rdx, message_limit, 0);
      REQUIRE(alice_messages.size() == 1);
      CHECK(alice_messages[0].direction == radix_relay::signal::MessageDirection::Outgoing);
      CHECK(alice_messages[0].content == plaintext);

      auto bob_messages = bob->get_conversation_messages(alice_rdx, message_limit, 0);
      REQUIRE(bob_messages.size() == 1);
      CHECK(bob_messages[0].direction == radix_relay::signal::MessageDirection::Incoming);
      CHECK(bob_messages[0].content == plaintext);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }

  SECTION("get_conversations returns conversations ordered by most recent")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "Bob");

      const std::string msg1 = "First message";
      const std::vector<uint8_t> msg1_bytes(msg1.begin(), msg1.end());
      std::ignore = alice->wrap_message(bob_rdx, msg1_bytes);

      std::this_thread::sleep_for(timestamp_gap);

      const std::string msg2 = "Second message";
      const std::vector<uint8_t> msg2_bytes(msg2.begin(), msg2.end());
      std::ignore = alice->wrap_message(bob_rdx, msg2_bytes);

      auto conversations = alice->get_conversations(false);
      REQUIRE(conversations.size() == 1);
      CHECK(conversations[0].rdx_fingerprint == bob_rdx);

      auto messages = alice->get_conversation_messages(bob_rdx, message_limit, 0);
      REQUIRE(messages.size() == 2);
      CHECK(messages[0].content == msg2);
      CHECK(messages[1].content == msg1);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }

  SECTION("Unread count tracking and mark as read")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "Bob");

      auto alice_bundle_info = alice->generate_prekey_bundle_announcement("test-0.1.0");
      auto alice_bundle_json = nlohmann::json::parse(alice_bundle_info.announcement_json);
      auto alice_bundle_base64 = alice_bundle_json["content"].template get<std::string>();
      auto alice_rdx = bob->add_contact_and_establish_session_from_base64(alice_bundle_base64, "Alice");

      const std::string msg1 = "Message 1";
      const std::vector<uint8_t> msg1_bytes(msg1.begin(), msg1.end());
      auto encrypted1 = alice->wrap_message(bob_rdx, msg1_bytes);
      std::ignore = radix_relay_test::unwrap_message(*bob, encrypted1);

      const std::string msg2 = "Message 2";
      const std::vector<uint8_t> msg2_bytes(msg2.begin(), msg2.end());
      auto encrypted2 = alice->wrap_message(bob_rdx, msg2_bytes);
      std::ignore = radix_relay_test::unwrap_message(*bob, encrypted2);

      auto unread_count = bob->get_unread_count(alice_rdx);
      CHECK(unread_count == 2);

      bob->mark_conversation_read(alice_rdx);

      auto unread_after = bob->get_unread_count(alice_rdx);
      CHECK(unread_after == 0);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }

  SECTION("Delete individual message")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "Bob");

      const std::string msg1 = "Keep this";
      const std::vector<uint8_t> msg1_bytes(msg1.begin(), msg1.end());
      std::ignore = alice->wrap_message(bob_rdx, msg1_bytes);

      const std::string msg2 = "Delete this";
      const std::vector<uint8_t> msg2_bytes(msg2.begin(), msg2.end());
      std::ignore = alice->wrap_message(bob_rdx, msg2_bytes);

      auto messages = alice->get_conversation_messages(bob_rdx, message_limit, 0);
      REQUIRE(messages.size() == 2);

      auto message_to_delete_id = messages[0].id;
      alice->delete_message(message_to_delete_id);

      auto messages_after = alice->get_conversation_messages(bob_rdx, message_limit, 0);
      REQUIRE(messages_after.size() == 1);
      CHECK(messages_after[0].content == msg1);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }

  SECTION("Delete entire conversation")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "Bob");

      const std::string msg1 = "Message 1";
      const std::vector<uint8_t> msg1_bytes(msg1.begin(), msg1.end());
      std::ignore = alice->wrap_message(bob_rdx, msg1_bytes);

      const std::string msg2 = "Message 2";
      const std::vector<uint8_t> msg2_bytes(msg2.begin(), msg2.end());
      std::ignore = alice->wrap_message(bob_rdx, msg2_bytes);

      auto messages = alice->get_conversation_messages(bob_rdx, message_limit, 0);
      REQUIRE(messages.size() == 2);

      alice->delete_conversation(bob_rdx);

      auto messages_after = alice->get_conversation_messages(bob_rdx, message_limit, 0);
      CHECK(messages_after.empty());

      auto conversations = alice->get_conversations(false);
      CHECK(conversations.empty());
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }

  SECTION("Message pagination")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "Bob");

      for (std::uint32_t i = 0; i < message_limit; i++) {
        std::string msg = "Message " + std::to_string(i);
        const std::vector<uint8_t> msg_bytes(msg.begin(), msg.end());
        [[maybe_unused]] auto encrypted = alice->wrap_message(bob_rdx, msg_bytes);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }

      auto page1 = alice->get_conversation_messages(bob_rdx, page_size, 0);
      REQUIRE(page1.size() == 5);

      auto page2 = alice->get_conversation_messages(bob_rdx, page_size, page_size);
      REQUIRE(page2.size() == 5);

      CHECK(page1[0].timestamp > page2[0].timestamp);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }

  SECTION("Millisecond timestamp precision")
  {
    {
      auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
      auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);

      auto bob_bundle_info = bob->generate_prekey_bundle_announcement("test-0.1.0");
      auto bob_bundle_json = nlohmann::json::parse(bob_bundle_info.announcement_json);
      auto bob_bundle_base64 = bob_bundle_json["content"].template get<std::string>();
      auto bob_rdx = alice->add_contact_and_establish_session_from_base64(bob_bundle_base64, "Bob");

      const std::string msg1 = "First";
      const std::vector<uint8_t> msg1_bytes(msg1.begin(), msg1.end());
      std::ignore = alice->wrap_message(bob_rdx, msg1_bytes);

      std::this_thread::sleep_for(std::chrono::milliseconds(2));

      const std::string msg2 = "Second";
      const std::vector<uint8_t> msg2_bytes(msg2.begin(), msg2.end());
      std::ignore = alice->wrap_message(bob_rdx, msg2_bytes);

      auto messages = alice->get_conversation_messages(bob_rdx, message_limit, 0);
      REQUIRE(messages.size() == 2);
      CHECK(messages[0].timestamp > messages[1].timestamp);
      CHECK(messages[0].content == msg2);
      CHECK(messages[1].content == msg1);
    }
    std::filesystem::remove(alice_db);
    std::filesystem::remove(bob_db);
  }
}

TEST_CASE("signal::bridge hides the sender of a message", "[signal][wrapper][privacy]")
{
  const auto temp_dir = std::filesystem::path(radix_relay::platform::get_temp_directory());
  const auto alice_db = (temp_dir / "test_hide_sender_alice.db").string();
  const auto bob_db = (temp_dir / "test_hide_sender_bob.db").string();
  std::filesystem::remove(alice_db);
  std::filesystem::remove(bob_db);

  {
    const auto alice = std::make_shared<radix_relay::signal::bridge>(alice_db);
    const auto bob = std::make_shared<radix_relay::signal::bridge>(bob_db);
    const auto alice_bundle =
      nlohmann::json::parse(alice->generate_prekey_bundle_announcement("test-0.1.0").announcement_json);
    const auto bob_bundle =
      nlohmann::json::parse(bob->generate_prekey_bundle_announcement("test-0.1.0").announcement_json);
    const auto alice_nostr_pubkey = alice_bundle["pubkey"].get<std::string>();
    const auto bob_rdx =
      alice->add_contact_and_establish_session_from_base64(bob_bundle["content"].get<std::string>(), "bob");

    const std::string plaintext = "meet at the bridge";
    const auto event_json = alice->wrap_message(bob_rdx, { plaintext.begin(), plaintext.end() });
    const auto event = nlohmann::json::parse(event_json);

    CHECK(event["kind"] == 1059);
    CHECK(event["tags"] == nlohmann::json::array({ nlohmann::json::array({ "p", bob_bundle["pubkey"] }) }));
    CHECK(event_json.find(alice_nostr_pubkey) == std::string::npos);
    CHECK(event_json.find(alice->get_node_fingerprint()) == std::string::npos);
    CHECK(event_json.find(plaintext) == std::string::npos);

    CHECK(radix_relay_test::unwrap_message(*bob, event_json).sender_rdx == alice->get_node_fingerprint());
    CHECK_FALSE(bob->unwrap_message(event_json).has_value());
  }

  std::filesystem::remove(alice_db);
  std::filesystem::remove(bob_db);
}
