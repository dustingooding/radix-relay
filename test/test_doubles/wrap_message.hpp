#pragma once

#include <cstdint>
#include <signal/signal_bridge.hpp>
#include <signal_types/signal_types.hpp>
#include <stdexcept>
#include <string>
#include <vector>

namespace radix_relay_test {

/// Queues a message and returns the event that holds it
inline auto wrap_message(const radix_relay::signal::bridge &bridge,
  const std::string &peer,
  const std::vector<std::uint8_t> &bytes) -> std::string
{
  bridge.queue_message(peer, bytes);
  const auto prepared = bridge.prepare_messages();
  if (prepared.ready.empty()) { throw std::runtime_error("Message was not encrypted"); }
  return prepared.ready.back().event_json;
}

}// namespace radix_relay_test
