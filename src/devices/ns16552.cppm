module;

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <utility>

#include <dynamips/macros.h>

export module devices.ns16552;

import jit.devices;
import jit.fifo;
import jit.memory;

export namespace dynamips::devices {
class ns16552 {
public:
  explicit ns16552(jit::memory::physical_address base) noexcept
      : base_(base), endpoint_{this, read, write} {}

  ns16552(const ns16552 &) = delete;
  fn operator=(const ns16552 &) -> ns16552 & = delete;

  fn descriptor() noexcept -> jit::devices::descriptor {
    return {&endpoint_,
            jit::devices::widths::byte,
            std::endian::big,
            {this,
             [](void *context) noexcept {
               let &self = *static_cast<ns16552 *>(context);
               self.channels_ = {};
               self.update_interrupt();
             },
             nullptr,
             [](void *context, jit::devices::interrupt_line line) noexcept {
               let &self = *static_cast<ns16552 *>(context);
               self.interrupt_ = line;
               self.update_interrupt();
             }}};
  }

  fn receive(std::span<const std::byte> bytes,
               bool auxiliary = false) noexcept -> std::size_t {
    const let accepted = channels_[auxiliary].rx.write(bytes);
    update_interrupt();
    return accepted;
  }

  template <typename Sink> fn drain(bool auxiliary, Sink &&sink) noexcept {
    let &port = channels_[auxiliary];
    const bool full = port.tx.available() == 0;
    let result = port.tx.drain(std::forward<Sink>(sink));
    if (full && port.tx.available() != 0)
      port.tx_pending = true;
    update_interrupt();
    return result;
  }

private:
  struct channel {
    jit::byte_fifo<4096> rx{};
    jit::byte_fifo<16384> tx{};
    std::array<std::uint8_t, 2> divisor{};
    std::uint8_t ier = 0, lcr = 0, mcr = 0, scratch = 0;
    bool fifo_enabled = false, tx_pending = true;

    fn pending() const noexcept -> unsigned {
      if ((ier & 1) && rx.size() != 0)
        return 4;
      if ((ier & 2) && tx_pending)
        return 2;
      return 1;
    }
  };

  jit::memory::physical_address base_;
  std::array<channel, 2> channels_{};
  jit::memory::device endpoint_;
  jit::devices::interrupt_line interrupt_;

  fn update_interrupt() noexcept -> void {
    interrupt_.update(channels_[0].pending() != 1 ||
                      channels_[1].pending() != 1);
  }

  static fn read(void *context, jit::memory::device_access access) noexcept
      -> std::expected<std::uint64_t, jit::memory::device_error> {
    let &self = *static_cast<ns16552 *>(context);
    const let offset = access.address.value - self.base_.value;
    if (offset >= 128)
      return std::unexpected(jit::memory::device_error::bus);
    const let reg = (offset >> 3) & 7;
    let &port = self.channels_[offset >> 6];
    if (reg < 2 && (port.lcr & 0x80))
      return port.divisor[reg];
    switch (reg) {
    case 0: {
      const let value = port.rx.pop();
      self.update_interrupt();
      return std::to_integer<unsigned>(value.value_or(std::byte{}));
    }
    case 1:
      return port.ier;
    case 2: {
      const let pending = port.pending();
      if (pending == 2) {
        port.tx_pending = false;
        self.update_interrupt();
      }
      return pending | (port.fifo_enabled ? 0xc0u : 0u);
    }
    case 3:
      return port.lcr;
    case 4:
      return port.mcr;
    case 5:
      return (port.tx.available() != 0 ? 0x60u : 0u) |
             (port.rx.size() != 0 ? 1u : 0u);
    case 6:
      return 0; // No external modem status signals.
    case 7:
      return port.scratch;
    default:
      return std::unexpected(jit::memory::device_error::bus);
    }
  }

  static fn write(void *context, jit::memory::device_access access,
                   std::uint64_t value) noexcept
      -> std::expected<void, jit::memory::device_error> {
    let &self = *static_cast<ns16552 *>(context);
    const let offset = access.address.value - self.base_.value;
    if (offset >= 128)
      return std::unexpected(jit::memory::device_error::bus);
    const let reg = (offset >> 3) & 7;
    let &port = self.channels_[offset >> 6];
    const let byte = static_cast<std::uint8_t>(value);
    if (reg < 2 && (port.lcr & 0x80)) {
      port.divisor[reg] = byte;
      return {};
    }
    switch (reg) {
    case 0:
      if (!port.tx.push(static_cast<std::byte>(byte)))
        return std::unexpected(jit::memory::device_error::bus);
      port.tx_pending = port.tx.available() != 0;
      break;
    case 1:
      if (!(port.ier & 2) && (byte & 2))
        port.tx_pending = port.tx.available() != 0;
      port.ier = byte & 0xf;
      break;
    case 2:
      port.fifo_enabled = (byte & 1) != 0;
      if (byte & 2)
        port.rx = {};
      // Output queued for the host has passed the guest transmit FIFO.
      if (byte & 4)
        port.tx_pending = port.tx.available() != 0;
      break;
    case 3:
      port.lcr = byte;
      break;
    case 4:
      if (byte & 0x10)
        return std::unexpected(jit::memory::device_error::bus);
      port.mcr = byte & 0xf;
      break;
    case 5:
    case 6:
      break; // Read-only status registers.
    case 7:
      port.scratch = byte;
      break;
    default:
      return std::unexpected(jit::memory::device_error::bus);
    }
    self.update_interrupt();
    return {};
  }
};
} // namespace dynamips::devices
