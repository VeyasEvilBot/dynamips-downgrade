module;

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

#include <dynamips/macros.h>

export module host.udp;

export namespace dynamips::host {
// One connected peer. A single owner polls at device service boundaries.
class udp_transport {
public:
  udp_transport(const udp_transport &) = delete;
  fn operator=(const udp_transport &) -> udp_transport & = delete;

  [[nodiscard]] static fn open(std::uint16_t local_port,
                                std::string_view remote_host,
                                std::uint16_t remote_port) noexcept
      -> std::expected<std::unique_ptr<udp_transport>, std::error_code> {
    if (remote_host.empty() ||
        remote_host.find('\0') != std::string_view::npos || !remote_port)
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    try {
      let result = std::unique_ptr<udp_transport>{new udp_transport};
      asio::ip::udp::resolver resolver{result->context_};
      std::error_code error;
      const let peers =
          resolver.resolve(remote_host, std::to_string(remote_port), error);
      if (error)
        return std::unexpected(error);
      for (const let &peer : peers) {
        const let protocol = peer.endpoint().protocol();
        error = result->socket_.open(protocol, error);
        if (!error)
          error = result->socket_.bind({protocol, local_port}, error);
        if (!error)
          error = result->socket_.connect(peer.endpoint(), error);
        if (!error)
          error = result->socket_.non_blocking(true, error);
        if (!error)
          return result;
        std::error_code close_error;
        if (result->socket_.is_open()) {
          close_error = result->socket_.close(close_error);
          if (close_error)
            return std::unexpected(close_error);
        }
      }
      return std::unexpected(
          error ? error
                : std::make_error_code(std::errc::address_not_available));
    } catch (const std::bad_alloc &) {
      return std::unexpected(
          std::make_error_code(std::errc::not_enough_memory));
    } catch (const std::system_error &error) {
      return std::unexpected(error.code());
    }
  }

  [[nodiscard]] fn send(std::span<const std::byte> bytes) noexcept
      -> std::expected<bool, std::error_code> {
    std::error_code error;
    const let written =
        socket_.send(asio::buffer(bytes.data(), bytes.size()), 0, error);
    if (blocked(error) || error == asio::error::no_buffer_space ||
        error == asio::error::connection_refused)
      return false;
    if (error)
      return std::unexpected(error);
    if (written != bytes.size())
      return std::unexpected(std::make_error_code(std::errc::io_error));
    return true;
  }

  [[nodiscard]] fn receive(std::span<std::byte> bytes) noexcept
      -> std::expected<std::optional<std::size_t>, std::error_code> {
    // An extra byte distinguishes an exact-sized frame from a truncated one
    // on systems that report a successful partial datagram receive.
    std::byte overflow;
    const std::array buffers{asio::buffer(bytes.data(), bytes.size()),
                             asio::buffer(&overflow, 1)};
    std::error_code error;
    const let received = socket_.receive(buffers, 0, error);
    // A connected UDP socket can report an ICMP error for a prior datagram
    // when the remote endpoint is starting or restarting.
    if (blocked(error) || error == asio::error::connection_refused)
      return std::nullopt;
    if (error)
      return std::unexpected(error);
    if (received > bytes.size())
      return std::unexpected(std::make_error_code(std::errc::message_size));
    return received;
  }

private:
  asio::io_context context_;
  asio::ip::udp::socket socket_{context_};

  udp_transport() = default;

  static fn blocked(std::error_code error) noexcept -> bool {
    return error == asio::error::would_block || error == asio::error::try_again;
  }
};
} // namespace dynamips::host
