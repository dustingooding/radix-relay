#include <async/async_queue.hpp>
#include <core/events.hpp>
#include <nostr/transport.hpp>
#include <transport/websocket_stream.hpp>

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace radix_relay::transport::test {

// Valid until 2126 for "localhost" only. The key protects nothing.
constexpr auto test_certificate = R"(-----BEGIN CERTIFICATE-----
MIIBljCCATugAwIBAgIUUMSliBbCZBt2yMgTsnt+WzdKzAAwCgYIKoZIzj0EAwIw
FDESMBAGA1UEAwwJbG9jYWxob3N0MCAXDTI2MTIyNzA1MDAzNloYDzIxMjYxMjAz
MDUwMDM2WjAUMRIwEAYDVQQDDAlsb2NhbGhvc3QwWTATBgcqhkjOPQIBBggqhkjO
PQMBBwNCAARpCNaq1vA90Wo5A461ED74pLOlYpK4EciZBjkbMFow8ydmqDv/tcqH
flWZJlIO9oqmZKgiTMkdN6t+RIDIrIHQo2kwZzAdBgNVHQ4EFgQU84iMY3SXE1vy
Y3oS5CHIupvrmw8wHwYDVR0jBBgwFoAU84iMY3SXE1vyY3oS5CHIupvrmw8wDwYD
VR0TAQH/BAUwAwEB/zAUBgNVHREEDTALgglsb2NhbGhvc3QwCgYIKoZIzj0EAwID
SQAwRgIhAMA7C4ATBAmCCc7o8+PcR5zlu8dTMdNefYqaECaYUryhAiEAhcZM0Hx4
rC8AOpJenOKbmE03DUSLGrEoSu3iqpBtcqs=
-----END CERTIFICATE-----
)";
constexpr auto test_private_key = R"(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgJrIIpbFXoPO5iLaI
jd0eXiM+SP/byPGhdZqB47LhTHShRANCAARpCNaq1vA90Wo5A461ED74pLOlYpK4
EciZBjkbMFow8ydmqDv/tcqHflWZJlIO9oqmZKgiTMkdN6t+RIDIrIHQ
-----END PRIVATE KEY-----
)";

/// TLS WebSocket server that sends back what it receives
class echo_server
{
public:
  explicit echo_server(const std::shared_ptr<boost::asio::io_context> &io_context)
    : ssl_context_(boost::asio::ssl::context::tls_server),
      acceptor_(*io_context, { boost::asio::ip::address_v4::loopback(), 0 })
  {
    ssl_context_.use_certificate_chain(boost::asio::buffer(std::string(test_certificate)));
    ssl_context_.use_private_key(boost::asio::buffer(std::string(test_private_key)), boost::asio::ssl::context::pem);
    boost::asio::co_spawn(*io_context, accept_clients(), boost::asio::detached);
  }

  [[nodiscard]] auto url(const std::string &host) const -> std::string
  {
    return "wss://" + host + ":" + std::to_string(acceptor_.local_endpoint().port());
  }

  auto refuse_clients_with(boost::beast::http::status status) -> void { refusal_ = status; }

  auto drop_client() -> void { boost::beast::get_lowest_layer(*client_).close(); }

private:
  using client_t = boost::beast::websocket::stream<boost::beast::ssl_stream<boost::beast::tcp_stream>>;

  auto accept_clients() -> boost::asio::awaitable<void>
  {
    while (true) {
      auto socket = co_await acceptor_.async_accept(boost::asio::use_awaitable);
      const auto client = std::make_shared<client_t>(std::move(socket), ssl_context_);
      client_ = client;
      try {
        co_await client->next_layer().async_handshake(
          boost::asio::ssl::stream_base::server, boost::asio::use_awaitable);
        if (refusal_.has_value()) {
          co_await refuse(client, *refusal_);
          continue;
        }
        co_await client->async_accept(boost::asio::use_awaitable);
        while (true) {
          boost::beast::flat_buffer message;
          co_await client->async_read(message, boost::asio::use_awaitable);
          co_await client->async_write(message.data(), boost::asio::use_awaitable);
        }
      } catch (const boost::system::system_error &) {
        // The client is gone, so wait for the next one
        continue;
      }
    }
  }

  static auto refuse(std::shared_ptr<client_t> client, boost::beast::http::status status)
    -> boost::asio::awaitable<void>
  {
    namespace http = boost::beast::http;
    boost::beast::flat_buffer buffer;
    http::request<http::string_body> request;
    co_await http::async_read(client->next_layer(), buffer, request, boost::asio::use_awaitable);

    http::response<http::string_body> response{ status, request.version(), "Not today" };
    response.prepare_payload();
    co_await http::async_write(client->next_layer(), response, boost::asio::use_awaitable);
  }

  boost::asio::ssl::context ssl_context_;
  boost::asio::ip::tcp::acceptor acceptor_;
  std::shared_ptr<client_t> client_;
  std::optional<boost::beast::http::status> refusal_;
};

struct connection_fixture
{
  std::shared_ptr<boost::asio::io_context> io_context{ std::make_shared<boost::asio::io_context>() };
  echo_server server{ io_context };
  std::shared_ptr<async::async_queue<core::events::transport::in_t>> in_queue{
    std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context)
  };
  std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> out_queue{
    std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context)
  };
  nostr::transport<websocket_stream> subject{
    [io_context = io_context]() { return std::make_shared<websocket_stream>(io_context, trust_test_server()); },
    io_context,
    in_queue,
    out_queue
  };

  static auto trust_test_server() -> boost::asio::ssl::context
  {
    boost::asio::ssl::context ssl_context(boost::asio::ssl::context::tlsv12_client);
    ssl_context.add_certificate_authority(boost::asio::buffer(std::string(test_certificate)));
    ssl_context.set_verify_mode(boost::asio::ssl::verify_peer);
    return ssl_context;
  }

  auto process(const core::events::transport::in_t &command) -> void
  {
    in_queue->push(command);
    boost::asio::co_spawn(*io_context, subject.run_once(), boost::asio::detached);
  }

  template<typename Event> [[nodiscard]] auto wait_for() const -> std::optional<Event>
  {
    constexpr auto patience = std::chrono::seconds(30);
    constexpr auto poll_interval = std::chrono::milliseconds(100);
    const auto deadline = std::chrono::steady_clock::now() + patience;
    while (std::chrono::steady_clock::now() < deadline) {
      io_context->run_one_for(poll_interval);
      const auto event = out_queue->try_pop();
      if (not event.has_value() or std::holds_alternative<core::events::transport::relay_added>(*event)) { continue; }
      if (not std::holds_alternative<Event>(*event)) { return std::nullopt; }
      return std::get<Event>(*event);
    }
    return std::nullopt;
  }

  [[nodiscard]] auto echoes(const std::vector<std::byte> &bytes) -> bool
  {
    process(core::events::transport::send{ .message_id = "message", .bytes = bytes });
    if (not wait_for<core::events::transport::sent>().has_value()) { return false; }
    const auto received = wait_for<core::events::transport::bytes_received>();
    return received.has_value() and received->bytes == bytes;
  }
};

TEST_CASE("websocket_stream connects again after the relay drops the connection", "[transport][websocket][reconnect]")
{
  constexpr int reconnections = 3;
  connection_fixture fixture;
  const core::events::transport::connect connect{ .url = fixture.server.url("localhost") };

  fixture.process(connect);
  CHECK(fixture.wait_for<core::events::transport::connected>().has_value());

  for (int attempt = 0; attempt < reconnections; ++attempt) {
    fixture.server.drop_client();
    CHECK(fixture.wait_for<core::events::transport::disconnected>().has_value());

    fixture.process(connect);
    CHECK(fixture.wait_for<core::events::transport::connected>().has_value());
    CHECK(fixture.echoes({ std::byte{ 1 }, std::byte{ 2 } }));
  }
}

TEST_CASE("websocket_stream connects again after disconnecting", "[transport][websocket][reconnect]")
{
  connection_fixture fixture;
  const core::events::transport::connect connect{ .url = fixture.server.url("localhost") };

  fixture.process(connect);
  CHECK(fixture.wait_for<core::events::transport::connected>().has_value());
  fixture.process(core::events::transport::disconnect{});
  CHECK(fixture.wait_for<core::events::transport::disconnected>().has_value());

  fixture.process(connect);
  CHECK(fixture.wait_for<core::events::transport::connected>().has_value());
  CHECK(fixture.echoes({ std::byte{ 1 } }));
}

TEST_CASE("websocket_stream carries long messages whole", "[transport][websocket]")
{
  constexpr std::size_t message_size = 200'000;
  connection_fixture fixture;

  fixture.process(core::events::transport::connect{ .url = fixture.server.url("localhost") });
  CHECK(fixture.wait_for<core::events::transport::connected>().has_value());
  CHECK(fixture.echoes(std::vector<std::byte>(message_size, std::byte{ 'x' })));
}

TEST_CASE("websocket_stream rejects a certificate that belongs to another host", "[transport][websocket][tls]")
{
  connection_fixture fixture;

  fixture.process(core::events::transport::connect{ .url = fixture.server.url("127.0.0.1") });

  CHECK(fixture.wait_for<core::events::transport::connect_failed>().has_value());
}

TEST_CASE("websocket_stream reports the HTTP status of a relay that refuses the connection", "[transport][websocket]")
{
  connection_fixture fixture;
  fixture.server.refuse_clients_with(boost::beast::http::status::too_many_requests);

  fixture.process(core::events::transport::connect{ .url = fixture.server.url("localhost") });

  const auto failure =
    fixture.wait_for<core::events::transport::connect_failed>().value_or(core::events::transport::connect_failed{});
  CHECK_THAT(failure.error_message, Catch::Matchers::ContainsSubstring("HTTP 429 Too Many Requests"));
}

}// namespace radix_relay::transport::test
