#include "test_doubles/test_double_websocket_stream.hpp"
#include <async/async_queue.hpp>
#include <core/events.hpp>
#include <nostr/transport.hpp>

#include <boost/asio.hpp>
#include <boost/asio/experimental/channel_error.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <spdlog/spdlog.h>
#include <string>
#include <variant>
#include <vector>

namespace radix_relay::nostr::test {

namespace {
  auto take_relay_added(async::async_queue<core::events::session_orchestrator::in_t> &queue) -> bool
  {
    const auto event = queue.try_pop();
    return event.has_value() and std::holds_alternative<core::events::transport::relay_added>(*event);
  }
}// namespace

TEST_CASE("Transport processes connect command and establishes connection", "[nostr][transport][queue]")
{
  auto io_context = std::make_shared<boost::asio::io_context>();
  auto fake = std::make_shared<radix_relay::test::test_double_websocket_stream>(io_context);

  auto in_queue = std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context);
  auto out_queue = std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context);

  transport<radix_relay::test::test_double_websocket_stream> transport(
    [fake]() { return fake; }, io_context, in_queue, out_queue);

  in_queue->push(core::events::transport::connect{ .url = "wss://relay.damus.io" });

  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);

  io_context->run();

  const auto &connections = fake->get_connections();
  REQUIRE(connections.size() == 1);
  CHECK(connections[0].host == "relay.damus.io");
  CHECK(connections[0].port == "443");
  CHECK(connections[0].path == "/");
}

TEST_CASE("Transport pushes connected event with correct URL after connection", "[nostr][transport][queue]")
{
  auto io_context = std::make_shared<boost::asio::io_context>();
  auto fake = std::make_shared<radix_relay::test::test_double_websocket_stream>(io_context);

  auto in_queue = std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context);
  auto out_queue = std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context);

  transport<radix_relay::test::test_double_websocket_stream> transport(
    [fake]() { return fake; }, io_context, in_queue, out_queue);

  in_queue->push(core::events::transport::connect{ .url = "wss://relay.damus.io" });

  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);

  io_context->run();

  CHECK(take_relay_added(*out_queue));
  CHECK(out_queue->size() == 1);

  io_context->restart();
  auto future = boost::asio::co_spawn(*io_context, out_queue->pop(), boost::asio::use_future);
  io_context->run();
  auto event = future.get();

  CHECK(std::holds_alternative<core::events::transport::connected>(event));
  const auto &connected_evt = std::get<core::events::transport::connected>(event);
  CHECK(connected_evt.url == "wss://relay.damus.io");
  CHECK(connected_evt.type == core::events::transport_type::internet);
}

TEST_CASE("Transport emits bytes_received event when WebSocket receives data", "[nostr][transport][queue]")
{
  auto io_context = std::make_shared<boost::asio::io_context>();
  auto fake = std::make_shared<radix_relay::test::test_double_websocket_stream>(io_context);

  auto in_queue = std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context);
  auto out_queue = std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context);

  transport<radix_relay::test::test_double_websocket_stream> transport(
    [fake]() { return fake; }, io_context, in_queue, out_queue);

  in_queue->push(core::events::transport::connect{ .url = "wss://relay.damus.io" });
  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);
  io_context->run();
  io_context->restart();

  CHECK(take_relay_added(*out_queue));
  CHECK(out_queue->size() == 1);
  auto clear_future = boost::asio::co_spawn(*io_context, out_queue->pop(), boost::asio::use_future);
  io_context->run();
  clear_future.get();

  constexpr std::byte test_byte_1{ 0xAB };
  constexpr std::byte test_byte_2{ 0xCD };
  constexpr std::byte test_byte_3{ 0xEF };
  std::vector<std::byte> incoming_data{ test_byte_1, test_byte_2, test_byte_3 };
  fake->set_read_data(incoming_data);

  io_context->restart();
  io_context->run();

  CHECK(out_queue->size() == 1);

  io_context->restart();
  auto future = boost::asio::co_spawn(*io_context, out_queue->pop(), boost::asio::use_future);
  io_context->run();
  auto event = future.get();

  CHECK(std::holds_alternative<core::events::transport::bytes_received>(event));
  const auto &received_evt = std::get<core::events::transport::bytes_received>(event);
  CHECK(received_evt.bytes == incoming_data);
}

TEST_CASE("Transport processes send command and writes data to WebSocket", "[nostr][transport][queue]")
{
  auto io_context = std::make_shared<boost::asio::io_context>();
  auto fake = std::make_shared<radix_relay::test::test_double_websocket_stream>(io_context);

  auto in_queue = std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context);
  auto out_queue = std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context);

  transport<radix_relay::test::test_double_websocket_stream> transport(
    [fake]() { return fake; }, io_context, in_queue, out_queue);

  in_queue->push(core::events::transport::connect{ .url = "wss://relay.damus.io" });
  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);
  io_context->run();
  io_context->restart();

  CHECK(take_relay_added(*out_queue));
  CHECK(out_queue->size() == 1);
  auto clear_future2 = boost::asio::co_spawn(*io_context, out_queue->pop(), boost::asio::use_future);
  io_context->run();
  clear_future2.get();

  const std::vector<std::byte> data{ std::byte{ 0x01 }, std::byte{ 0x02 }, std::byte{ 0x03 } };
  in_queue->push(core::events::transport::send{ .message_id = "test-msg-id", .bytes = data });

  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);

  io_context->restart();
  io_context->run();

  const auto &writes = fake->get_writes();
  REQUIRE(writes.size() == 1);
  CHECK(writes[0].data == data);
}

TEST_CASE("Transport pushes sent event with message ID after sending data", "[nostr][transport][queue]")
{
  auto io_context = std::make_shared<boost::asio::io_context>();
  auto fake = std::make_shared<radix_relay::test::test_double_websocket_stream>(io_context);

  auto in_queue = std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context);
  auto out_queue = std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context);

  transport<radix_relay::test::test_double_websocket_stream> transport(
    [fake]() { return fake; }, io_context, in_queue, out_queue);

  in_queue->push(core::events::transport::connect{ .url = "wss://relay.damus.io" });
  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);
  io_context->run();
  io_context->restart();

  CHECK(take_relay_added(*out_queue));
  CHECK(out_queue->size() == 1);
  auto clear_future2 = boost::asio::co_spawn(*io_context, out_queue->pop(), boost::asio::use_future);
  io_context->run();
  clear_future2.get();

  const std::vector<std::byte> data{ std::byte{ 0x01 }, std::byte{ 0x02 }, std::byte{ 0x03 } };
  in_queue->push(core::events::transport::send{ .message_id = "test-msg-id", .bytes = data });

  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);

  io_context->restart();
  io_context->run();

  CHECK(out_queue->size() == 1);

  io_context->restart();
  auto future = boost::asio::co_spawn(*io_context, out_queue->pop(), boost::asio::use_future);
  io_context->run();
  auto event = future.get();

  CHECK(std::holds_alternative<core::events::transport::sent>(event));
  const auto &sent_evt = std::get<core::events::transport::sent>(event);
  CHECK(sent_evt.message_id == "test-msg-id");
}

TEST_CASE("Transport pushes disconnected event after processing disconnect command", "[nostr][transport][queue]")
{
  auto io_context = std::make_shared<boost::asio::io_context>();
  auto fake = std::make_shared<radix_relay::test::test_double_websocket_stream>(io_context);

  auto in_queue = std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context);
  auto out_queue = std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context);

  transport<radix_relay::test::test_double_websocket_stream> transport(
    [fake]() { return fake; }, io_context, in_queue, out_queue);

  in_queue->push(core::events::transport::connect{ .url = "wss://relay.damus.io" });
  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);
  io_context->run();
  io_context->restart();

  CHECK(take_relay_added(*out_queue));
  CHECK(out_queue->size() == 1);
  auto clear_future3 = boost::asio::co_spawn(*io_context, out_queue->pop(), boost::asio::use_future);
  io_context->run();
  clear_future3.get();

  in_queue->push(core::events::transport::disconnect{});

  boost::asio::co_spawn(*io_context, transport.run_once(), boost::asio::detached);

  io_context->restart();
  io_context->run();

  CHECK(out_queue->size() == 1);

  io_context->restart();
  auto future = boost::asio::co_spawn(*io_context, out_queue->pop(), boost::asio::use_future);
  io_context->run();
  auto event = future.get();

  CHECK(std::holds_alternative<core::events::transport::disconnected>(event));
}

struct transport_fixture
{
  using stream_t = radix_relay::test::test_double_websocket_stream;

  std::shared_ptr<boost::asio::io_context> io_context{ std::make_shared<boost::asio::io_context>() };
  std::shared_ptr<stream_t> stream{ std::make_shared<stream_t>(io_context) };
  std::shared_ptr<async::async_queue<core::events::transport::in_t>> in_queue{
    std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context)
  };
  std::shared_ptr<async::async_queue<core::events::session_orchestrator::in_t>> out_queue{
    std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context)
  };
  std::vector<std::shared_ptr<stream_t>> streams;///< One per relay, starting with `stream`
  transport<stream_t> subject;

  static constexpr core::reconnect_delays never_during_a_test{ .first = std::chrono::hours(1),
    .longest = std::chrono::hours(1) };
  static constexpr core::reconnect_delays almost_immediately{ .first = std::chrono::milliseconds(2),
    .longest = std::chrono::milliseconds(2) };

  explicit transport_fixture(core::reconnect_delays delays = never_during_a_test)
    : subject([this]() { return make_stream(); }, io_context, in_queue, out_queue, delays)
  {}

  auto make_stream() -> std::shared_ptr<stream_t>
  {
    streams.push_back(streams.empty() ? stream : std::make_shared<stream_t>(io_context));
    return streams.back();
  }

  auto connect_to_two_relays() -> void
  {
    process({ core::events::transport::connect{ .url = "wss://a.example" },
      core::events::transport::connect{ .url = "wss://b.example" } });
    CHECK(pop<core::events::transport::connected>().has_value());
    CHECK(pop<core::events::transport::connected>().has_value());
  }

  auto process(const std::vector<core::events::transport::in_t> &commands) -> void
  {
    for (const auto &command : commands) {
      in_queue->push(command);
      boost::asio::co_spawn(*io_context, subject.run_once(), boost::asio::detached);
    }
    // Does everything that is ready, but does not wait for the time to reconnect
    io_context->restart();
    io_context->poll();
  }

  template<typename Condition> auto run_until(Condition condition) const -> void
  {
    constexpr auto patience = std::chrono::seconds(30);
    const auto deadline = std::chrono::steady_clock::now() + patience;
    io_context->restart();
    while (not condition() and io_context->run_one_until(deadline) > 0) {}
  }

  auto run_until_connection_attempts(std::size_t count) const -> void
  {
    run_until([&]() -> bool { return stream->get_connections().size() >= count; });
  }

  template<typename Event> [[nodiscard]] auto pop() const -> std::optional<Event>
  {
    auto event = out_queue->try_pop();
    if constexpr (not std::same_as<Event, core::events::transport::relay_added>) {
      while (event.has_value() and std::holds_alternative<core::events::transport::relay_added>(*event)) {
        event = out_queue->try_pop();
      }
    }
    if (not event.has_value() or not std::holds_alternative<Event>(*event)) { return std::nullopt; }
    return std::get<Event>(*event);
  }
};

TEST_CASE("Transport reports a lost connection and refuses to send until reconnected", "[nostr][transport][reconnect]")
{
  transport_fixture fixture;
  const core::events::transport::connect connect{ .url = "wss://relay.damus.io" };
  const core::events::transport::send send{ .message_id = "message", .bytes = { std::byte{ 1 } } };

  fixture.stream->set_read_failure(true);
  fixture.process({ connect });
  CHECK(fixture.pop<core::events::transport::connected>().has_value());
  CHECK(fixture.pop<core::events::transport::disconnected>().has_value());

  fixture.process({ send });
  CHECK(fixture.pop<core::events::transport::send_failed>().has_value());

  fixture.stream->set_read_failure(false);
  fixture.process({ connect });
  CHECK(fixture.pop<core::events::transport::connected>().has_value());

  fixture.process({ send });
  CHECK(fixture.pop<core::events::transport::sent>().has_value());
}

TEST_CASE("Transport keeps trying to connect to a relay that refuses", "[nostr][transport][reconnect]")
{
  constexpr std::size_t attempts = 3;
  transport_fixture fixture(transport_fixture::almost_immediately);

  fixture.stream->set_connect_failure(true);
  fixture.in_queue->push(core::events::transport::connect{ .url = "wss://relay.example:444/path" });
  boost::asio::co_spawn(*fixture.io_context, fixture.subject.run_once(), boost::asio::detached);
  fixture.run_until_connection_attempts(attempts);
  fixture.stream->set_connect_failure(false);
  fixture.run_until([&]() -> bool { return fixture.stream->is_connected(); });

  const auto &connections = fixture.stream->get_connections();
  REQUIRE(connections.size() >= attempts);
  CHECK(connections.back().host == "relay.example");
  CHECK(connections.back().port == "444");
  CHECK(connections.back().path == "/path");
  CHECK(fixture.stream->is_connected());
}

TEST_CASE("Transport connects again after losing the connection", "[nostr][transport][reconnect]")
{
  transport_fixture fixture(transport_fixture::almost_immediately);

  fixture.stream->set_read_failure(true);
  fixture.in_queue->push(core::events::transport::connect{ .url = "wss://relay.damus.io" });
  boost::asio::co_spawn(*fixture.io_context, fixture.subject.run_once(), boost::asio::detached);
  fixture.run_until_connection_attempts(2);

  CHECK(fixture.stream->get_connections().size() == 2);
  CHECK(fixture.pop<core::events::transport::connected>().has_value());
  CHECK(fixture.pop<core::events::transport::disconnected>().has_value());
}

TEST_CASE("Transport stops trying to connect after a disconnect command", "[nostr][transport][reconnect]")
{
  transport_fixture fixture(transport_fixture::almost_immediately);

  fixture.stream->set_connect_failure(true);
  fixture.in_queue->push(core::events::transport::connect{ .url = "wss://relay.damus.io" });
  boost::asio::co_spawn(*fixture.io_context, fixture.subject.run_once(), boost::asio::detached);
  fixture.run_until_connection_attempts(2);
  fixture.process({ core::events::transport::disconnect{} });

  const auto attempts = fixture.stream->get_connections().size();
  CHECK(attempts >= 2);
  constexpr auto time_for_many_attempts = std::chrono::milliseconds(100);
  fixture.io_context->restart();
  fixture.io_context->run_for(time_for_many_attempts);
  CHECK(fixture.stream->get_connections().size() == attempts);
}

TEST_CASE("Transport keeps a separate connection to every relay", "[nostr][transport][relays]")
{
  transport_fixture fixture;
  fixture.connect_to_two_relays();
  const std::vector<std::byte> data{ std::byte{ 1 } };

  SECTION("sends to all relays unless one is named")
  {
    fixture.process({ core::events::transport::send{ .message_id = "all", .bytes = data } });
    fixture.process({ core::events::transport::send{ .message_id = "one", .bytes = data, .url = "wss://b.example" } });

    CHECK(fixture.streams.at(0)->get_writes().size() == 1);
    CHECK(fixture.streams.at(1)->get_writes().size() == 2);
  }

  SECTION("tells which relay sent data")
  {
    fixture.streams.at(1)->set_read_data(data);
    fixture.process({});

    const auto received = fixture.pop<core::events::transport::bytes_received>();
    CHECK(received.value_or(core::events::transport::bytes_received{}).url == "wss://b.example");
  }

  SECTION("disconnects from one relay")
  {
    fixture.process({ core::events::transport::disconnect{ .url = "WSS://B.example/" } });
    const auto disconnected = fixture.pop<core::events::transport::disconnected>();
    REQUIRE(disconnected.has_value());
    if (disconnected.has_value()) {
      CHECK(disconnected->url == "wss://b.example");
      CHECK(disconnected->is_final);
    }

    fixture.process({ core::events::transport::send{ .message_id = "all", .bytes = data } });
    CHECK(fixture.streams.at(0)->get_writes().size() == 1);
    CHECK(fixture.streams.at(1)->get_writes().empty());
  }

  SECTION("disconnects from all relays")
  {
    fixture.process({ core::events::transport::disconnect{} });

    CHECK(fixture.pop<core::events::transport::disconnected>().has_value());
    CHECK(fixture.pop<core::events::transport::disconnected>().has_value());
    CHECK_FALSE(fixture.streams.at(0)->is_connected());
    CHECK_FALSE(fixture.streams.at(1)->is_connected());
  }
}

TEST_CASE("Transport does not add the same relay twice", "[nostr][transport][relays]")
{
  transport_fixture fixture;

  fixture.process({ core::events::transport::connect{ .url = "wss://relay.example" } });
  fixture.process({ core::events::transport::connect{ .url = "wss://Relay.example:443/" } });

  CHECK(fixture.streams.size() == 1);
}

TEST_CASE("Transport reports a relay as added even if it cannot be reached", "[nostr][transport][relays]")
{
  transport_fixture fixture;
  fixture.stream->set_connect_failure(true);

  fixture.process({ core::events::transport::connect{ .url = "ws://unsupported.example" },
    core::events::transport::connect{ .url = "Relay.example" },
    core::events::transport::connect{ .url = "wss://relay.example" } });

  std::vector<std::string> added;
  while (const auto event = fixture.out_queue->try_pop()) {
    if (const auto *relay = std::get_if<core::events::transport::relay_added>(&*event)) { added.push_back(relay->url); }
  }
  CHECK(added == std::vector<std::string>{ "wss://relay.example" });
}

TEST_CASE("Transport keeps other relays when one of them is lost", "[nostr][transport][relays]")
{
  transport_fixture fixture;
  fixture.connect_to_two_relays();

  fixture.streams.at(0)->set_read_failure(true);
  fixture.streams.at(0)->set_read_data({ std::byte{ 1 } });
  fixture.process({});
  CHECK(fixture.pop<core::events::transport::bytes_received>().has_value());
  const auto lost = fixture.pop<core::events::transport::disconnected>();
  REQUIRE(lost.has_value());
  if (lost.has_value()) {
    CHECK(lost->url == "wss://a.example");
    CHECK_FALSE(lost->is_final);
  }

  fixture.process({ core::events::transport::send{ .message_id = "message", .bytes = { std::byte{ 1 } } } });
  const auto sent = fixture.pop<core::events::transport::sent>();
  CHECK(sent.value_or(core::events::transport::sent{}).url == "wss://b.example");
}

TEST_CASE("Transport does not retry an address that it does not support", "[nostr][transport][reconnect]")
{
  transport_fixture fixture(transport_fixture::almost_immediately);

  fixture.process({ core::events::transport::connect{ .url = "ws://relay.damus.io" } });

  CHECK(fixture.pop<core::events::transport::connect_failed>().has_value());
  CHECK(fixture.stream->get_connections().empty());
}

TEST_CASE("Transport keeps retrying the current relay after an unsupported address", "[nostr][transport][reconnect]")
{
  transport_fixture fixture(transport_fixture::almost_immediately);

  fixture.stream->set_connect_failure(true);
  fixture.process({ core::events::transport::connect{ .url = "wss://relay.example:444/path" } });
  fixture.process({ core::events::transport::connect{ .url = "ws://unsupported.example" } });
  const auto attempts = fixture.stream->get_connections().size();
  fixture.run_until_connection_attempts(attempts + 3);

  const auto &connections = fixture.stream->get_connections();
  REQUIRE(connections.size() > attempts);
  CHECK(connections.back().host == "relay.example");
  CHECK(connections.back().port == "444");
  CHECK(connections.back().path == "/path");
}

TEST_CASE("Transport delivers a long message in one piece", "[nostr][transport][receive]")
{
  constexpr std::size_t message_size = 200'000;
  transport_fixture fixture;

  fixture.process({ core::events::transport::connect{ .url = "wss://relay.damus.io" } });
  CHECK(fixture.pop<core::events::transport::connected>().has_value());
  fixture.stream->set_read_data(std::vector<std::byte>(message_size, std::byte{ 1 }));
  fixture.process({});

  const auto received = fixture.pop<core::events::transport::bytes_received>();
  REQUIRE(received.has_value());
  if (received.has_value()) { CHECK(received->bytes.size() == message_size); }
}

TEST_CASE("Transport writes messages one at a time and in order", "[nostr][transport][send]")
{
  transport_fixture fixture;
  fixture.process({ core::events::transport::connect{ .url = "wss://relay.damus.io" } });
  CHECK(fixture.pop<core::events::transport::connected>().has_value());

  fixture.process({ core::events::transport::send{ .message_id = "first", .bytes = { std::byte{ 1 } } },
    core::events::transport::send{ .message_id = "second", .bytes = { std::byte{ 2 } } },
    core::events::transport::send{ .message_id = "third", .bytes = { std::byte{ 3 } } } });

  CHECK_FALSE(fixture.stream->had_overlapping_writes());
  for (const std::string message_id : { "first", "second", "third" }) {
    const auto sent = fixture.pop<core::events::transport::sent>();
    REQUIRE(sent.has_value());
    if (sent.has_value()) { CHECK(sent->message_id == message_id); }
  }
}

TEST_CASE("Transport respects cancellation signal while waiting", "[nostr][transport][cancellation]")
{
  struct test_state
  {
    std::atomic<bool> coroutine_done{ false };
  };

  auto io_context = std::make_shared<boost::asio::io_context>();
  auto fake = std::make_shared<radix_relay::test::test_double_websocket_stream>(io_context);
  auto in_queue = std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context);
  auto out_queue = std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context);
  auto cancel_signal = std::make_shared<boost::asio::cancellation_signal>();
  auto cancel_slot = std::make_shared<boost::asio::cancellation_slot>(cancel_signal->slot());
  auto trans = std::make_shared<transport<radix_relay::test::test_double_websocket_stream>>(
    [fake]() { return fake; }, io_context, in_queue, out_queue);

  auto state = std::make_shared<test_state>();

  boost::asio::co_spawn(
    *io_context,
    [](std::shared_ptr<transport<radix_relay::test::test_double_websocket_stream>> transport_ptr,
      std::shared_ptr<test_state> test_state_ptr,
      std::shared_ptr<boost::asio::cancellation_slot> c_slot) -> boost::asio::awaitable<void> {
      try {
        co_await transport_ptr->run(c_slot);
      } catch (const boost::system::system_error &err) {
        if (err.code() != boost::asio::error::operation_aborted
            and err.code() != boost::asio::experimental::error::channel_cancelled
            and err.code() != boost::asio::experimental::error::channel_closed) {
          throw;
        }
      }
      test_state_ptr->coroutine_done = true;
    }(trans, state, cancel_slot),
    boost::asio::detached);

  io_context->poll();

  cancel_signal->emit(boost::asio::cancellation_type::terminal);
  io_context->run();

  CHECK(state->coroutine_done);
}

}// namespace radix_relay::nostr::test
