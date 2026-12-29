#include <catch2/catch_test_macros.hpp>
#include <nostr/relay_address.hpp>
#include <stdexcept>
#include <string>

namespace radix_relay::nostr::test {

TEST_CASE("relay_address reads every part of an address", "[nostr][relay_address]")
{
  const auto address = relay_address::parse("wss://relay.example:444/path");

  CHECK(address.host == "relay.example");
  CHECK(address.port == "444");
  CHECK(address.path == "/path");
  CHECK(address.to_url() == "wss://relay.example:444/path");
}

TEST_CASE("relay_address gives one URL for all spellings of an address", "[nostr][relay_address]")
{
  for (const std::string spelling :
    { "wss://relay.example", "relay.example", "wss://relay.example/", "WSS://Relay.Example:443" }) {
    CHECK(relay_address::parse(spelling).to_url() == "wss://relay.example");
  }
}

TEST_CASE("relay_address refuses addresses that cannot be used", "[nostr][relay_address]")
{
  for (const std::string address : { "ws://relay.example", "https://relay.example", "wss://", "" }) {
    CHECK_THROWS_AS(relay_address::parse(address), std::runtime_error);
  }
}

}// namespace radix_relay::nostr::test
