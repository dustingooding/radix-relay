#pragma once


#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

namespace radix_relay::transport {

/**
 * @brief Parameters for establishing a WebSocket connection.
 */
struct websocket_connection_params
{
  std::string_view host;///< Hostname or IP address
  std::string_view port;///< Port number (typically "443" for wss://)
  std::string_view path;///< WebSocket path (e.g., "/" or "/api/v1")
};

/**
 * @brief WebSocket stream with TLS support.
 *
 * Provides asynchronous operations for secure WebSocket connections using Boost.Beast.
 */
class websocket_stream
{
public:
  using connection_params_t = websocket_connection_params;

private:
  static constexpr std::chrono::seconds connection_timeout{ 30 };
  static constexpr std::chrono::seconds idle_timeout{ 120 };

  struct connection;

  std::shared_ptr<boost::asio::io_context> io_context_;
  boost::asio::ssl::context ssl_context_;
  boost::asio::ip::tcp::resolver resolver_;
  std::shared_ptr<connection> connection_;///< Shared with pending operations, which may outlive its replacement

public:
  /**
   * @brief Constructs a WebSocket stream.
   *
   * @param io_context Boost.Asio io_context for async operations
   * @param ssl_context TLS settings, including which certificate authorities to trust
   */
  explicit websocket_stream(const std::shared_ptr<boost::asio::io_context> &io_context,
    boost::asio::ssl::context ssl_context = make_ssl_context());

  /**
   * @brief Creates TLS settings that trust the system's certificate authorities.
   *
   * @return TLS client context
   */
  [[nodiscard]] static auto make_ssl_context() -> boost::asio::ssl::context;

  /**
   * @brief Asynchronously connects to a WebSocket endpoint, replacing any earlier connection.
   *
   * Fails unless the server's certificate is valid for the host.
   *
   * @param params Connection parameters (host, port, path)
   * @param handler Completion handler called with error code and bytes transferred
   */
  auto async_connect(websocket_connection_params params,
    std::function<void(const boost::system::error_code &, std::size_t)> handler) -> void;

  /**
   * @brief Asynchronously writes data to the WebSocket.
   *
   * @param data Data bytes to write
   * @param handler Completion handler called with error code and bytes transferred
   */
  auto async_write(std::span<const std::byte> data,
    std::function<void(const boost::system::error_code &, std::size_t)> handler) -> void;

  /**
   * @brief Asynchronously reads one message from the WebSocket.
   *
   * Fails, and closes the connection, if the message does not fit in the buffer.
   *
   * @param buffer Buffer to store received data
   * @param handler Completion handler called with error code and bytes transferred
   */
  auto async_read(const boost::asio::mutable_buffer &buffer,
    std::function<void(const boost::system::error_code &, std::size_t)> handler) -> void;

  /**
   * @brief Asynchronously closes the WebSocket connection, or abandons an attempt to connect.
   *
   * @param handler Completion handler called with error code and bytes transferred
   */
  auto async_close(std::function<void(const boost::system::error_code &, std::size_t)> handler) -> void;
};


}// namespace radix_relay::transport
