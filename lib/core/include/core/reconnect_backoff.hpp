#pragma once

#include <algorithm>
#include <chrono>
#include <random>

namespace radix_relay::core {

/// Limits for the waiting time between attempts to connect
struct reconnect_delays
{
  std::chrono::milliseconds first{ std::chrono::seconds(1) };///< Longest wait before the first new attempt
  std::chrono::milliseconds longest{ std::chrono::minutes(5) };///< Limit for all later waits
  std::chrono::milliseconds stable_after{ std::chrono::minutes(1) };///< Connection time that counts as a success
};

/**
 * @brief Decides how long to wait before connecting again.
 *
 * The limit doubles with every attempt. Each wait is a random time between half the limit and the limit, so that
 * clients that lost the same server do not all come back at the same moment.
 */
class reconnect_backoff
{
public:
  explicit reconnect_backoff(reconnect_delays delays) : delays_(delays), limit_(delays.first) {}

  /**
   * @brief Returns the next waiting time and doubles the limit for the one after it.
   */
  [[nodiscard]] auto next_delay() -> std::chrono::milliseconds
  {
    std::uniform_int_distribution<std::chrono::milliseconds::rep> delay(limit_.count() / 2, limit_.count());
    limit_ = std::min(limit_ * 2, delays_.longest);
    return std::chrono::milliseconds(delay(random_));
  }

  /**
   * @brief Starts again with the shortest wait.
   */
  auto reset() -> void { limit_ = delays_.first; }

  /**
   * @brief Starts again with the shortest wait if the connection lasted long enough.
   *
   * @param duration How long the connection lasted
   */
  auto connection_lasted(std::chrono::steady_clock::duration duration) -> void
  {
    if (duration >= delays_.stable_after) { reset(); }
  }

private:
  reconnect_delays delays_;
  std::chrono::milliseconds limit_;
  std::mt19937 random_{ std::random_device{}() };
};

}// namespace radix_relay::core
