#include <transport/websocket_stream.hpp>

#include <boost/asio/ssl/host_name_verification.hpp>
#include <string>
#include <utility>

namespace radix_relay::transport {

namespace beast = boost::beast;

struct websocket_stream::connection
{
  beast::websocket::stream<beast::ssl_stream<beast::tcp_stream>> ws;
  beast::flat_buffer read_buffer;

  connection(boost::asio::io_context &io_context, boost::asio::ssl::context &ssl_context)
    : ws(boost::asio::make_strand(io_context), ssl_context)
  {}
};

websocket_stream::websocket_stream(const std::shared_ptr<boost::asio::io_context> &io_context,
  boost::asio::ssl::context ssl_context)
  : io_context_(io_context), ssl_context_(std::move(ssl_context)), resolver_(*io_context),
    connection_(std::make_shared<connection>(*io_context_, ssl_context_))
{}

auto websocket_stream::make_ssl_context() -> boost::asio::ssl::context
{
  boost::asio::ssl::context ssl_context(boost::asio::ssl::context::tlsv12_client);
  ssl_context.set_default_verify_paths();
  ssl_context.set_verify_mode(boost::asio::ssl::verify_peer);
  return ssl_context;
}

auto websocket_stream::async_connect(websocket_connection_params params,
  std::function<void(const boost::system::error_code &, std::size_t)> handler) -> void
{
  auto host_str = std::string(params.host);
  auto port_str = std::string(params.port);
  auto path_str = std::string(params.path);

  // A TLS stream cannot be used again after it was closed or failed
  resolver_.cancel();
  beast::get_lowest_layer(connection_->ws).close();
  connection_ = std::make_shared<connection>(*io_context_, ssl_context_);

  resolver_.async_resolve(host_str,
    port_str,
    [connection = connection_, host_str, path_str, handler = std::move(handler)](
      const boost::system::error_code &error_code,
      const boost::asio::ip::tcp::resolver::results_type &results) mutable -> void {
      if (error_code) {
        handler(error_code, 0);
        return;
      }

      beast::get_lowest_layer(connection->ws).expires_after(connection_timeout);

      beast::get_lowest_layer(connection->ws)
        .async_connect(results,
          [connection, host_str, path_str, handler = std::move(handler)](const boost::system::error_code &connect_error,
            const boost::asio::ip::tcp::endpoint & /*endpoint*/) mutable -> void {
            if (connect_error) {
              handler(connect_error, 0);
              return;
            }

            auto &tls = connection->ws.next_layer();
            tls.set_verify_callback(boost::asio::ssl::host_name_verification(host_str));

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast,hicpp-no-array-decay)
            if (not SSL_set_tlsext_host_name(tls.native_handle(), host_str.c_str())) {
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
              handler(boost::asio::error::operation_not_supported, 0);
              return;
            }

            tls.async_handshake(boost::asio::ssl::stream_base::client,
              [connection, host_str, path_str, handler = std::move(handler)](
                const boost::system::error_code &ssl_error) mutable -> void {
                if (ssl_error) {
                  handler(ssl_error, 0);
                  return;
                }

                beast::get_lowest_layer(connection->ws).expires_never();

                // Pings reveal that the network is gone even if nothing closed the connection
                connection->ws.set_option(beast::websocket::stream_base::timeout{
                  .handshake_timeout = connection_timeout, .idle_timeout = idle_timeout, .keep_alive_pings = true });
                connection->ws.set_option(
                  beast::websocket::stream_base::decorator([](beast::websocket::request_type &req) -> void {
                    req.set(beast::http::field::user_agent, std::string(BOOST_BEAST_VERSION_STRING) + " radix-relay");
                  }));

                connection->ws.async_handshake(host_str,
                  path_str,
                  [connection, handler = std::move(handler)](
                    const boost::system::error_code &ws_error) -> void { handler(ws_error, 0); });
              });
          });
    });
}

auto websocket_stream::async_write(const std::span<const std::byte> data,
  std::function<void(const boost::system::error_code &, std::size_t)> handler) -> void
{
  connection_->ws.async_write(boost::asio::buffer(data.data(), data.size()),
    [connection = connection_, handler = std::move(handler)](const boost::system::error_code &error_code,
      std::size_t bytes_transferred) -> void { handler(error_code, bytes_transferred); });
}

auto websocket_stream::async_read(const boost::asio::mutable_buffer &buffer,
  std::function<void(const boost::system::error_code &, std::size_t)> handler) -> void
{
  connection_->read_buffer.clear();
  connection_->ws.read_message_max(buffer.size());
  connection_->ws.async_read(connection_->read_buffer,
    [connection = connection_, buffer, handler = std::move(handler)](
      const boost::system::error_code &error_code, std::size_t /*bytes_transferred*/) -> void {
      if (error_code) {
        handler(error_code, 0);
        return;
      }
      handler(error_code, boost::asio::buffer_copy(buffer, connection->read_buffer.data()));
    });
}

auto websocket_stream::async_close(std::function<void(const boost::system::error_code &, std::size_t)> handler) -> void
{
  if (not connection_->ws.is_open()) {
    resolver_.cancel();
    beast::get_lowest_layer(connection_->ws).close();
    boost::asio::post(*io_context_, [handler = std::move(handler)]() -> void { handler({}, 0); });
    return;
  }

  connection_->ws.async_close(beast::websocket::close_code::normal,
    [connection = connection_, handler = std::move(handler)](
      const boost::system::error_code &error_code) -> void { handler(error_code, 0); });
}

}// namespace radix_relay::transport
