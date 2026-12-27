#include <transport/websocket_stream.hpp>

#include <algorithm>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <spdlog/spdlog.h>
#include <string>
#include <utility>

namespace radix_relay::transport {

namespace beast = boost::beast;

namespace {

  /// Describes the HTTP status of a server that answered without opening a WebSocket
  class refusal_category_t final : public boost::system::error_category
  {
  public:
    [[nodiscard]] auto name() const noexcept -> const char * override { return "radix_relay.websocket_refusal"; }

    [[nodiscard]] auto message(int status) const -> std::string override
    {
      const auto reason = beast::http::obsolete_reason(beast::http::int_to_status(static_cast<unsigned>(status)));
      return "The server refused the WebSocket connection: HTTP " + std::to_string(status) + " " + std::string(reason);
    }
  };

  auto refusal_category() -> const refusal_category_t &
  {
    static const refusal_category_t category;
    return category;
  }

  /// Shortens text from the server and hides characters that could forge log lines
  auto safe_for_log(std::string text) -> std::string
  {
    constexpr std::size_t max_length = 300;
    constexpr char first_printable = ' ';
    constexpr char last_printable = '~';
    text.resize(std::min(text.size(), max_length));
    std::ranges::replace_if(
      text, [](char character) { return character < first_printable or character > last_printable; }, ' ');
    return text;
  }

  auto explain_refusal(const boost::system::error_code &error, const beast::websocket::response_type &response)
    -> boost::system::error_code
  {
    if (error != beast::websocket::error::upgrade_declined) { return error; }

    const boost::system::error_code refusal(static_cast<int>(response.result_int()), refusal_category());
    spdlog::warn("[websocket_stream] {}. Server: '{}', Retry-After: '{}', body: '{}'",
      refusal.message(),
      safe_for_log(std::string(response[beast::http::field::server])),
      safe_for_log(std::string(response[beast::http::field::retry_after])),
      safe_for_log(response.body()));
    return refusal;
  }

}// namespace

struct websocket_stream::connection
{
  beast::websocket::stream<beast::ssl_stream<beast::tcp_stream>> ws;
  beast::websocket::response_type handshake_response;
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

                connection->ws.async_handshake(connection->handshake_response,
                  host_str,
                  path_str,
                  [connection, handler = std::move(handler)](const boost::system::error_code &ws_error) -> void {
                    handler(explain_refusal(ws_error, connection->handshake_response), 0);
                  });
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
