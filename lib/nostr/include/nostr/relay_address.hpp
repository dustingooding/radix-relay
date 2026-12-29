#pragma once

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <string_view>

namespace radix_relay::nostr {

/// Parts of a relay's WebSocket address
struct relay_address
{
  std::string host;
  std::string port;
  std::string path;

  /**
   * @brief Parses an address such as "wss://relay.example:444/path". The scheme is optional.
   *
   * @param address Address as the user entered it
   * @return Parts of the address, with the host in lower case
   * @throws std::runtime_error if the address has no host or a scheme other than wss
   */
  [[nodiscard]] static auto parse(std::string_view address) -> relay_address
  {
    constexpr std::string_view scheme_separator = "://";
    if (const auto separator = address.find(scheme_separator); separator != std::string_view::npos) {
      if (to_lower(address.substr(0, separator)) != "wss") {
        throw std::runtime_error("Only secure WebSocket addresses (wss://) are supported.");
      }
      address.remove_prefix(separator + scheme_separator.size());
    }

    const auto path_start = std::min(address.find('/'), address.size());
    const auto authority = address.substr(0, path_start);
    const auto path = address.substr(path_start);
    const auto host_end = std::min(authority.find(':'), authority.size());
    const auto port = host_end < authority.size() ? authority.substr(host_end + 1) : std::string_view{};

    auto host = to_lower(authority.substr(0, host_end));
    if (host.empty()) { throw std::runtime_error("The relay address has no host."); }
    return { .host = std::move(host),
      .port = std::string(port.empty() ? default_port : port),
      .path = std::string(path.empty() ? "/" : path) };
  }

  /// Returns the same text for every spelling of the same address
  [[nodiscard]] auto to_url() const -> std::string
  {
    return "wss://" + host + (port == default_port ? "" : ":" + port) + (path == "/" ? "" : path);
  }

private:
  static constexpr std::string_view default_port = "443";

  [[nodiscard]] static auto to_lower(std::string_view text) -> std::string
  {
    std::string result(text);
    std::ranges::transform(
      result, result.begin(), [](unsigned char letter) { return static_cast<char>(std::tolower(letter)); });
    return result;
  }
};

}// namespace radix_relay::nostr
