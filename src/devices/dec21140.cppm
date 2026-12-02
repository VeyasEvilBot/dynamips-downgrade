module;

// DEC21140 device behavior adapted from Dynamips (Christophe Fillot,
// 2005–2006).
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <system_error>

#include <dynamips/macros.h>

export module devices.dec21140;

import devices.gt64120;
import jit.devices;
import jit.memory;

export namespace dynamips::devices {
struct ethernet_link {
  void *context = nullptr;
  fn (*send)(void *, std::span<const std::byte>) noexcept
      -> std::expected<bool, std::error_code> = nullptr;
  fn (*receive)(void *, std::span<std::byte>) noexcept
      -> std::expected<std::optional<std::size_t>, std::error_code> = nullptr;
};

// The router owns the DMA address space, interrupt target and link. Callbacks
// can only perform host I/O from the PCI service hook.
class dec21140 {
public:
  static constexpr std::size_t max_frame = 2048;

  explicit dec21140(jit::memory::address_space &memory,
                    jit::devices::interrupt_line interrupt = {}) noexcept
      : memory_(memory), interrupt_(interrupt), registers_{this, read, write} {
    reset_controller();
  }

  dec21140(const dec21140 &) = delete;
  fn operator=(const dec21140 &) -> dec21140 & = delete;

  fn attach(ethernet_link link) noexcept -> void { link_ = link; }

  fn configuration(std::uint8_t root, std::uint8_t bridge) noexcept
      -> pci_function {
    return {root,
            0,
            0,
            0,
            this,
            config_read,
            config_write,
            bridge,
            [](void *context, jit::memory::device_access access) noexcept
                -> std::optional<std::uint64_t> {
              const let &self = *static_cast<dec21140 *>(context);
              return (self.command_ & 2) ? self.bar_.offset(access)
                                         : std::nullopt;
            },
            &registers_,
            {this,
             [](void *context) noexcept {
               let &self = *static_cast<dec21140 *>(context);
               self.command_ = 0;
               self.latency_ = 0;
               self.interrupt_line_ = 0;
               self.bar_.write(0);
               self.reset_controller();
             },
             [](void *context) noexcept {
               return static_cast<dec21140 *>(context)->service();
             }}};
  }

  [[nodiscard]] fn service() noexcept -> std::expected<void, std::error_code> {
    if (!(command_ & 4))
      return {};
    for (unsigned i = 0; i < service_limit && (csr_[6] & start_tx) && csr_[4];
         i++) {
      const let sent = transmit();
      if (!sent)
        return std::unexpected(sent.error());
      if (!*sent)
        break;
    }
    for (unsigned i = 0;
         i < service_limit && link_.receive && (csr_[6] & start_rx) && csr_[3];
         i++) {
      if (!pending_rx_) {
        const let received = link_.receive(link_.context, rx_frame_);
        if (!received)
          return std::unexpected(received.error());
        pending_rx_ = *received;
        if (!pending_rx_)
          break;
        if (*pending_rx_ > rx_frame_.size()) {
          pending_rx_.reset();
          return std::unexpected(std::make_error_code(std::errc::message_size));
        }
      }
      if (!receive(std::span{rx_frame_}.first(*pending_rx_)))
        break;
      pending_rx_.reset();
    }
    return {};
  }

private:
  static constexpr unsigned service_limit = 16;
  static constexpr std::uint32_t own = 0x80000000;
  static constexpr std::uint32_t chained = 0x01000000, end_ring = 0x02000000;
  static constexpr std::uint32_t setup = 0x08000000, first = 0x20000000,
                                 last = 0x40000000, completion = 0x80000000;
  static constexpr std::uint32_t tx_interrupt = 0x0001, rx_interrupt = 0x0040,
                                 rx_unavailable = 0x0080, dma_fault = 0x2000;
  static constexpr std::uint32_t normal_events = 0x0045,
                                 abnormal_events = 0x2baa;
  static constexpr std::uint32_t normal_summary = 0x10000,
                                 abnormal_summary = 0x8000;
  static constexpr std::uint32_t start_rx = 0x0002, start_tx = 0x2000;
  static constexpr std::uint32_t promisc = 0x0040;

  using mac = std::array<std::byte, 6>;
  using descriptor = std::array<std::uint32_t, 4>;

  struct rx_segment {
    std::uint32_t address;
    descriptor words;
    std::size_t first_bytes, second_bytes;
  };

  jit::memory::address_space &memory_;
  jit::devices::interrupt_line interrupt_;
  jit::memory::device registers_;
  pci_memory_bar bar_{128};
  std::uint16_t command_ = 0;
  std::uint16_t latency_ = 0;
  std::uint8_t interrupt_line_ = 0;
  ethernet_link link_{};
  std::array<std::uint32_t, 16> csr_{};
  std::uint32_t rx_cursor_ = 0, tx_cursor_ = 0;
  std::array<std::byte, max_frame> rx_frame_{};
  std::optional<std::size_t> pending_rx_;
  std::array<mac, 16> addresses_{};
  bool address_filter_configured_ = false;
  std::array<std::array<std::uint16_t, 32>, 32> phy_{};
  unsigned mii_bits_ = 0;
  std::uint32_t mii_input_ = 0, mii_output_ = 0;

  fn reset_controller() noexcept -> void {
    csr_ = {};
    csr_[0] = 0xfff80000;
    csr_[5] = 0xfc000000;
    rx_cursor_ = tx_cursor_ = 0;
    address_filter_configured_ = false;
    phy_ = {};
    mii_bits_ = 0;
    mii_input_ = mii_output_ = 0;
    update_irq();
  }

  fn update_irq() noexcept -> void {
    let &status = csr_[5];
    status &= ~(normal_summary | abnormal_summary);
    if (status & normal_events)
      status |= normal_summary;
    if (status & abnormal_events)
      status |= abnormal_summary;
    const let enabled = status & csr_[7];
    interrupt_.update(
        ((enabled & normal_summary) && (enabled & normal_events)) ||
        ((enabled & abnormal_summary) && (enabled & abnormal_events)));
  }

  fn event(std::uint32_t bits) noexcept -> void {
    csr_[5] |= bits;
    update_irq();
  }

  fn bus_fault() noexcept -> bool {
    csr_[6] &= ~(start_tx | start_rx);
    event(dma_fault);
    return false;
  }

  fn mii(std::uint32_t value) noexcept -> void {
    constexpr std::uint32_t input = 0x20000, output = 0x80000;
    csr_[9] = value;
    if ((value & ~input) == 0x54000) {
      if (mii_output_ & 0x80000000u)
        csr_[9] |= output;
      else
        csr_[9] &= ~output;
      mii_output_ <<= 1;
    } else if ((value & ~input) == 0x12000) {
      const bool bit = (value & input) != 0;
      if (!mii_bits_ && bit)
        return;
      mii_input_ = (mii_input_ << 1) | static_cast<unsigned>(bit);
      mii_bits_++;
      if ((mii_bits_ == 2 && mii_input_ != 1) ||
          (mii_bits_ == 4 && mii_input_ != 6 && mii_input_ != 5)) {
        mii_bits_ = 0;
        mii_input_ = 0;
      } else if (mii_bits_ == 14 && (mii_input_ >> 10) == 6) {
        const let reg = mii_input_ & 31;
        const let phy = (mii_input_ >> 5) & 31;
        const let data = reg == 1 ? (link_.send ? 4u : 0u) : phy_[phy][reg];
        mii_output_ = data << 15;
        mii_bits_ = 0;
        mii_input_ = 0;
      } else if (mii_bits_ == 32) {
        const let reg = (mii_input_ >> 18) & 31;
        const let phy = (mii_input_ >> 23) & 31;
        if (((mii_input_ >> 16) & 3) == 2)
          phy_[phy][reg] = static_cast<std::uint16_t>(mii_input_);
        mii_bits_ = 0;
        mii_input_ = 0;
      }
    }
  }

  static fn config_read(void *context, std::uint8_t reg) noexcept
      -> std::uint32_t {
    const let &self = *static_cast<dec21140 *>(context);
    switch (reg) {
    case 0:
      return 0x00091011;
    case 4:
      return self.command_;
    case 8:
      return 0x02000011;
    case 0x0c:
      return self.latency_;
    case 0x14:
      return self.bar_.read();
    case 0x3c:
      return 0x100u | self.interrupt_line_;
    default:
      return 0;
    }
  }

  static fn config_write(void *context, std::uint8_t reg,
                          std::uint32_t value) noexcept -> void {
    let &self = *static_cast<dec21140 *>(context);
    switch (reg) {
    case 4:
      self.command_ = static_cast<std::uint16_t>(value & 0x0146u);
      break;
    case 0x0c:
      self.latency_ = static_cast<std::uint16_t>(value);
      break;
    case 0x14:
      self.bar_.write(value);
      break;
    case 0x3c:
      self.interrupt_line_ = static_cast<std::uint8_t>(value);
      break;
    default:
      break;
    }
  }

  static fn read(void *context, jit::memory::device_access access) noexcept
      -> std::expected<std::uint64_t, jit::memory::device_error> {
    if (access.size != jit::memory::access_size::word)
      return std::unexpected(jit::memory::device_error::unsupported_size);
    let &self = *static_cast<dec21140 *>(context);
    const let offset = access.address.value;
    if (offset >= self.csr_.size() * 8 || offset % 8)
      return std::unexpected(jit::memory::device_error::bus);
    const let reg = offset / 8;
    let value = self.csr_[reg];
    if (reg == 5) {
      if (self.csr_[6] & start_rx)
        value |= 3u << 17;
      if (self.csr_[6] & start_tx)
        value |= 3u << 20;
    } else if (reg == 8) {
      self.csr_[reg] = 0;
    }
    return value;
  }

  static fn write(void *context, jit::memory::device_access access,
                   std::uint64_t data) noexcept
      -> std::expected<void, jit::memory::device_error> {
    if (access.size != jit::memory::access_size::word)
      return std::unexpected(jit::memory::device_error::unsupported_size);
    let &self = *static_cast<dec21140 *>(context);
    const let offset = access.address.value;
    if (offset >= self.csr_.size() * 8 || offset % 8)
      return std::unexpected(jit::memory::device_error::bus);
    const let reg = offset / 8;
    const let value = static_cast<std::uint32_t>(data);
    switch (reg) {
    case 0:
      if (value & 1)
        self.reset_controller();
      else
        self.csr_[0] = value;
      break;
    case 1:
    case 2:
    case 8:
      break;
    case 3:
      self.rx_cursor_ = self.csr_[reg] = value & ~3u;
      break;
    case 4:
      self.tx_cursor_ = self.csr_[reg] = value & ~3u;
      break;
    case 5:
      self.csr_[5] &= ~(value & (normal_events | abnormal_events));
      self.update_irq();
      break;
    case 7:
      self.csr_[reg] = value;
      self.update_irq();
      break;
    case 9:
      self.mii(value);
      break;
    default:
      self.csr_[reg] = value;
      break;
    }
    return {};
  }

  fn dma_descriptor(std::uint32_t address) const noexcept
      -> std::optional<descriptor> {
    const let bytes = memory_.read_physical({address}, sizeof(descriptor));
    if (!bytes || (address & 3))
      return std::nullopt;
    descriptor words;
    std::memcpy(words.data(), bytes->data(), bytes->size());
    if constexpr (std::endian::native == std::endian::little)
      for (let &word : words)
        word = std::byteswap(word);
    return words;
  }

  fn dma_status(std::uint32_t address, std::uint32_t status) noexcept
      -> bool {
    if constexpr (std::endian::native == std::endian::little)
      status = std::byteswap(status);
    return memory_
        .write_physical({address}, std::as_bytes(std::span{&status, 1}))
        .has_value();
  }

  fn next(std::uint32_t address, const descriptor &words,
            std::uint32_t base) const noexcept -> std::uint32_t {
    if (words[1] & end_ring)
      return base;
    if (words[1] & chained)
      return words[3];
    return address + static_cast<std::uint32_t>(sizeof(descriptor)) +
           (csr_[0] & 0x7c);
  }

  static fn segments(const descriptor &words) noexcept
      -> std::array<std::size_t, 2> {
    return {words[1] & 0x7ffu,
            (words[1] & chained) ? 0u : (words[1] >> 11) & 0x7ffu};
  }

  fn configure_filter(std::span<const std::byte, 192> bytes) noexcept
      -> void {
    for (std::size_t i = 0; i < addresses_.size(); i++)
      for (std::size_t j = 0; j < addresses_[i].size(); j++)
        addresses_[i][j] = bytes[i * 12 + j * 2 - (j & 1)];
    address_filter_configured_ = true;
  }

  fn transmit() noexcept -> std::expected<bool, std::error_code> {
    std::array<std::uint32_t, 128> descriptors;
    std::array<std::byte, max_frame> frame;
    let cursor = tx_cursor_;
    std::size_t total = 0, count = 0;
    std::uint32_t controls = 0, status = 0;
    do {
      const let words = dma_descriptor(cursor);
      if (!words || count == descriptors.size())
        return bus_fault();
      if (!((*words)[0] & own))
        return false;
      descriptors[count++] = cursor;
      controls |= (*words)[1];
      cursor = next(cursor, *words, csr_[4]);
      if ((*words)[1] & setup) {
        const let bytes = memory_.read_physical({(*words)[2]}, 192);
        if (!bytes)
          return bus_fault();
        configure_filter(bytes->first<192>());
        break;
      }
      if (!(controls & first))
        break;
      const let lengths = segments(*words);
      for (std::size_t i = 0; i < lengths.size(); i++) {
        if (!lengths[i])
          continue;
        if (lengths[i] > frame.size() - total) {
          status = 0x8002; // Error summary and underflow.
          break;
        }
        const let bytes = memory_.read_physical({(*words)[i + 2]}, lengths[i]);
        if (!bytes)
          return bus_fault();
        std::ranges::copy(*bytes,
                          frame.begin() + static_cast<std::ptrdiff_t>(total));
        total += lengths[i];
      }
    } while (!(controls & last));
    if (!status && total && !(controls & setup)) {
      if (link_.send) {
        const let sent =
            link_.send(link_.context, std::span{frame}.first(total));
        if (!sent || !*sent)
          return sent;
      } else {
        status = 0x8400; // Error summary and loss of carrier.
      }
    }
    for (std::size_t i = count; i > 0; i--)
      if (!dma_status(descriptors[i - 1], i == count ? status : 0u))
        return bus_fault();
    tx_cursor_ = cursor;
    if (controls & completion)
      event(tx_interrupt);
    return true;
  }

  fn receive(std::span<const std::byte> frame) noexcept -> bool {
    if (frame.size() < 14) {
      csr_[8] = (csr_[8] + 1) & 0x1ffff;
      return true;
    }
    const bool multicast = (std::to_integer<unsigned>(frame[0]) & 1) != 0;
    if (!multicast && !(csr_[6] & promisc) &&
        (!address_filter_configured_ ||
         std::ranges::none_of(addresses_, [&](const mac &addr) {
           return std::ranges::equal(addr, frame.first<6>());
         })))
      return true;

    std::array<rx_segment, 128> descriptors;
    let cursor = rx_cursor_;
    std::size_t count = 0, remaining = frame.size();
    while (remaining) {
      const let words = dma_descriptor(cursor);
      if (!words || count == descriptors.size())
        return bus_fault();
      if (!((*words)[0] & own) || (count && cursor == rx_cursor_)) {
        if (!(csr_[5] & rx_unavailable))
          event(rx_unavailable);
        return false;
      }
      const let lengths = segments(*words);
      const let first_len = std::min(lengths[0], remaining);
      const let second_len = std::min(lengths[1], remaining - first_len);
      if ((first_len && !memory_.read_physical({(*words)[2]}, first_len)) ||
          (second_len && !memory_.read_physical({(*words)[3]}, second_len)))
        return bus_fault();
      descriptors[count++] = {cursor, *words, first_len, second_len};
      remaining -= first_len + second_len;
      cursor = next(cursor, *words, csr_[3]);
    }

    const let length = static_cast<std::uint32_t>(frame.size() + 4);
    for (const let &segment : std::span{descriptors}.first(count)) {
      if (segment.first_bytes &&
          !memory_.write_physical({segment.words[2]},
                                  frame.first(segment.first_bytes)))
        return bus_fault();
      frame = frame.subspan(segment.first_bytes);
      if (segment.second_bytes &&
          !memory_.write_physical({segment.words[3]},
                                  frame.first(segment.second_bytes)))
        return bus_fault();
      frame = frame.subspan(segment.second_bytes);
    }
    for (std::size_t i = count; i > 0; i--) {
      let status = i == count ? (length << 16) | 0x100u : 0u;
      if (i == count && multicast)
        status |= 0x400;
      if (i == 1)
        status |= 0x200;
      if (!dma_status(descriptors[i - 1].address, status))
        return bus_fault();
    }
    rx_cursor_ = cursor;
    event(rx_interrupt);
    return true;
  }
};
} // namespace dynamips::devices
