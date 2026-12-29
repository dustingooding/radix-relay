#include <chrono>
#include <core/connection_monitor.hpp>
#include <fmt/format.h>
#include <platform/time_utils.hpp>

namespace radix_relay::core {

namespace {

  auto now_in_seconds() -> std::uint64_t
  {
    return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  }

  auto describe(const transport_state &state) -> std::string
  {
    if (state.connected) { return fmt::format("Connected ({})", state.url); }
    if (state.error.empty()) { return fmt::format("Connecting ({})", state.url); }
    return fmt::format("Failed ({}: {})", state.url, state.error);
  }

  /// Returns one line per endpoint
  auto describe(std::string_view name, const std::vector<transport_state> &endpoints) -> std::string
  {
    if (endpoints.empty()) { return fmt::format("  {}: Not connected\n", name); }

    std::string lines;
    for (const auto &endpoint : endpoints) { lines += fmt::format("  {}: {}\n", name, describe(endpoint)); }
    return lines;
  }

}// namespace

auto connection_monitor::handle(const events::transport::connected &event) -> void
{
  states_[{ event.type, event.url }] =
    transport_state{ .connected = true, .url = event.url, .error = "", .timestamp = now_in_seconds() };
}

auto connection_monitor::handle(const events::transport::connect_failed &event) -> void
{
  states_[{ event.type, event.url }] = transport_state{
    .connected = false, .url = event.url, .error = event.error_message, .timestamp = now_in_seconds()
  };
}

auto connection_monitor::handle(const events::transport::disconnected &event) -> void
{
  const auto entry = states_.find({ event.type, event.url });
  if (entry == states_.end()) { return; }

  if (event.is_final) {
    states_.erase(entry);
    return;
  }
  entry->second.connected = false;
  entry->second.error = "";
  entry->second.timestamp = now_in_seconds();
}

auto connection_monitor::handle(const events::transport::send_failed &event) -> void
{
  const auto entry = states_.find({ event.type, event.url });
  if (entry == states_.end()) { return; }

  entry->second.error = event.error_message;
  entry->second.timestamp = now_in_seconds();
}

auto connection_monitor::handle([[maybe_unused]] const events::connection_monitor::query_status &event) -> void
{
  const auto status = get_status();
  auto message = fmt::format("Network Status:\n{}{}  Active Sessions: 0\n",
    describe("Internet", status.internet),
    describe("BLE Mesh", status.bluetooth));
  display_out_queue_->push(events::display_message{ .message = message,
    .contact_rdx = std::nullopt,
    .timestamp = platform::current_timestamp_ms(),
    .source_type = events::display_message::source::system });
}

auto connection_monitor::get_status() const -> connection_status
{
  connection_status status;
  for (const auto &[key, state] : states_) {
    auto &endpoints = key.first == events::transport_type::internet ? status.internet : status.bluetooth;
    endpoints.push_back(state);
  }
  return status;
}

}// namespace radix_relay::core
