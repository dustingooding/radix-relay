#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <core/reconnect_backoff.hpp>

namespace radix_relay::core::test {

using std::chrono::seconds;

constexpr reconnect_delays delays{ .first = seconds(1), .longest = seconds(5), .stable_after = seconds(60) };

auto check_next_delay_is_up_to(reconnect_backoff &backoff, std::chrono::milliseconds limit) -> void
{
  const auto delay = backoff.next_delay();
  CHECK(delay >= limit / 2);
  CHECK(delay <= limit);
}

TEST_CASE("reconnect_backoff waits longer after every attempt, up to a limit", "[core][reconnect]")
{
  reconnect_backoff backoff(delays);

  for (const auto limit : { seconds(1), seconds(2), seconds(4), seconds(5), seconds(5) }) {
    check_next_delay_is_up_to(backoff, limit);
  }
}

TEST_CASE("reconnect_backoff starts again only after a connection that lasted", "[core][reconnect]")
{
  reconnect_backoff backoff(delays);
  check_next_delay_is_up_to(backoff, seconds(1));

  backoff.connection_lasted(delays.stable_after / 2);
  check_next_delay_is_up_to(backoff, seconds(2));

  backoff.connection_lasted(delays.stable_after);
  check_next_delay_is_up_to(backoff, seconds(1));
}

}// namespace radix_relay::core::test
