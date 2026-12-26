#pragma once

#include <signal/signal_bridge.hpp>
#include <signal_types/signal_types.hpp>
#include <stdexcept>
#include <string>

namespace radix_relay_test {

/// Unwraps an event that is expected to hold a message
inline auto unwrap_message(const radix_relay::signal::bridge &bridge, const std::string &event_json)
  -> radix_relay::signal::received_message
{
  auto message = bridge.unwrap_message(event_json);
  if (not message.has_value()) { throw std::runtime_error("Event holds no new message"); }
  return *message;
}

}// namespace radix_relay_test
