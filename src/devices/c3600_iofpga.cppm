module;

#include <array>
#include <bit>
#include <cstdint>
#include <expected>
#include <span>

#include <dynamips/macros.h>

export module devices.c3600_iofpga;

import devices.bootflash;
import devices.serial_eeprom;
import jit.devices;
import jit.memory;

export namespace dynamips::devices {
// Empty NM bays and a fixed backplane, based on the register layout in
// common/dev_c3600_iofpga.c (Christophe Fillot).
class c3600_iofpga {
public:
  c3600_iofpga(jit::memory::physical_address base, std::uint8_t chassis_id,
               std::span<const std::uint16_t> eeprom, bootflash &flash) noexcept
      : base_(base), chassis_id_(chassis_id), flash_(flash),
        mainboard_{nmc93c46{eeprom}}, endpoint_{this, read, write} {}

  c3600_iofpga(const c3600_iofpga &) = delete;
  fn operator=(const c3600_iofpga &) -> c3600_iofpga & = delete;

  fn descriptor() noexcept -> jit::devices::descriptor {
    using jit::devices::widths;
    return {&endpoint_,
            widths::byte | widths::half | widths::word,
            std::endian::big,
            {this,
             [](void *context) noexcept {
               let &self = *static_cast<c3600_iofpga *>(context);
               self.mainboard_.reset();
               self.disconnected_eeprom_pins_.fill(0xff);
               self.flash_.set_write_enabled(true);
               self.flash_control_ = 0xff;
               for (let &port : self.slots_)
                 port.reset();
               self.io_mask_ = 0;
               self.control_ = 0;
               self.board_output_ = 0;
               self.slot_control_ = 0;
               self.slot_output_ = 0;
               self.backplane_control_ = 0;
               self.slot_interrupt_mask_ = 0x12;
               self.environment_mask_ = 0;
               self.chip_select_ = 0xff;
             },
             nullptr}};
  }

private:
  struct eeprom_port {
    nmc93c46 chip{};
    std::uint32_t pins = 0;

    fn reset() noexcept -> void {
      chip.reset();
      pins = 0;
    }

    fn read(unsigned select, unsigned out) const noexcept -> std::uint32_t {
      if (!(pins & select))
        return pins;
      return (pins & ~out) | (chip.output() ? out : 0);
    }

    fn write(std::uint32_t value, unsigned select, unsigned clock,
               unsigned in) noexcept -> void {
      pins = value;
      chip.write((value & select) != 0, (value & clock) != 0,
                 (value & in) != 0);
    }
  };

  jit::memory::physical_address base_;
  std::uint8_t chassis_id_;
  bootflash &flash_;
  eeprom_port mainboard_;
  std::array<eeprom_port, 7> slots_{};
  std::array<std::uint8_t, 3> disconnected_eeprom_pins_{0xff, 0xff, 0xff};
  std::uint8_t flash_control_ = 0xff;
  std::uint8_t io_mask_ = 0;
  std::uint16_t control_ = 0;
  std::uint8_t board_output_ = 0;
  std::uint16_t slot_control_ = 0;
  std::uint8_t slot_output_ = 0;
  std::uint8_t backplane_control_ = 0;
  std::uint16_t slot_interrupt_mask_ = 0x12;
  std::uint16_t environment_mask_ = 0;
  std::uint8_t chip_select_ = 0xff;
  jit::memory::device endpoint_;

  fn is_3660() const noexcept -> bool { return chassis_id_ == (3 << 5); }

  fn backplane(unsigned offset) const noexcept -> bool {
    return offset == (is_3660() ? 0x10000u : 0x0000eu);
  }

  fn slot(unsigned offset) noexcept -> eeprom_port * {
    if (!is_3660())
      return offset == 0x10008 ? &slots_[0] : nullptr;
    if (offset >= 0x1000a && offset <= 0x1000f)
      return &slots_[offset - 0x1000a + 1];
    return offset == 0x20006 ? &slots_[0] : nullptr;
  }

  static fn read(void *context, jit::memory::device_access access) noexcept
      -> std::expected<std::uint64_t, jit::memory::device_error> {
    let &self = *static_cast<c3600_iofpga *>(context);
    const let offset =
        static_cast<unsigned>(access.address.value - self.base_.value);
    if (self.backplane(offset))
      return self.mainboard_.read(1, 8) | (self.is_3660() ? 0x80u : 0u);
    if (const let *port = self.slot(offset))
      return port->read(0x10, 0x80);
    switch (offset) {
    case 0x00008:
      return self.flash_control_;
    case 0x0000a: // Bootflash size encoding.
      return 0x1000;
    case 0x10004: // No insertion or removal events.
      return 0;
    case 0x10006: // Active-low module presence.
    case 0x10008:
      return 0xffff;
    case 0x20008:
      return self.io_mask_;
    case 0x30000:
      return self.chassis_id_;
    case 0x30004: // Normal thermal and power status.
      return 0x21;
    default:
      break;
    }
    if (self.is_3660()) {
      switch (offset) {
      case 0x10010: // No network, module management or external IRQs pending.
      case 0x10014:
      case 0x10018: // Fan and power supply status.
      case 0x10020: // Idle OIR state machines.
      case 0x10022:
      case 0x10024:
      case 0x2000a:
      case 0x20010:
        return 0;
      case 0x10016:
        return self.slot_interrupt_mask_;
      case 0x1001a:
        return self.environment_mask_;
      case 0x20000:
      case 0x20002:
      case 0x20004:
        return 0xff00u | self.disconnected_eeprom_pins_[(offset - 0x20000) / 2];
      case 0x20018:
        return self.backplane_control_;
      case 0x30008:
        return self.chip_select_;
      default:
        break;
      }
    } else {
      switch (offset) {
      case 0x20000:
      case 0x20001:
      case 0x20002:
      case 0x20003:
      case 0x20004:
      case 0x20006:
        return 0;
      case 0x30002:
        return self.control_;
      default:
        break;
      }
    }
    return std::unexpected(jit::memory::device_error::bus);
  }

  static fn write(void *context, jit::memory::device_access access,
                   std::uint64_t value) noexcept
      -> std::expected<void, jit::memory::device_error> {
    let &self = *static_cast<c3600_iofpga *>(context);
    const let offset =
        static_cast<unsigned>(access.address.value - self.base_.value);
    const let word = static_cast<std::uint32_t>(value);
    if (self.backplane(offset)) {
      self.mainboard_.write(word, 1, 2, 4);
      return {};
    }
    if (let *port = self.slot(offset)) {
      port->write(word, 0x10, 4, 0x40);
      return {};
    }
    switch (offset) {
    case 0x00008: // Flash programming voltage enable.
      self.flash_control_ = static_cast<std::uint8_t>((word & 4) | 0xfb);
      self.flash_.set_write_enabled((word & 4) != 0);
      return {};
    case 0x0000c: // Watchdog strobe.
    case 0x10004: // Clear OIR events.
      return {};
    case 0x10002:
      if (self.is_3660() && access.size == jit::memory::access_size::half) {
        self.slot_control_ = static_cast<std::uint16_t>(word);
        return {};
      }
      break;
    case 0x10016:
      if (self.is_3660()) {
        self.slot_interrupt_mask_ = static_cast<std::uint16_t>(word);
        return {};
      }
      break;
    case 0x1001a:
      if (self.is_3660()) {
        self.environment_mask_ = static_cast<std::uint16_t>(word);
        return {};
      }
      break;
    case 0x20000:
    case 0x20002:
    case 0x20004:
      // No serial memories are fitted on these ports. Data out is pulled high.
      if (self.is_3660()) {
        self.disconnected_eeprom_pins_[(offset - 0x20000) / 2] =
            static_cast<std::uint8_t>(word | 0x80);
        return {};
      }
      break;
    case 0x20012:
      if (self.is_3660() && access.size == jit::memory::access_size::byte) {
        self.slot_output_ = static_cast<std::uint8_t>(word);
        return {};
      }
      break;
    case 0x20018:
      if (self.is_3660() && access.size == jit::memory::access_size::byte) {
        self.backplane_control_ = static_cast<std::uint8_t>(word);
        return {};
      }
      break;
    case 0x20008:
      self.io_mask_ = static_cast<std::uint8_t>(word);
      return {};
    case 0x30002:
      if (!self.is_3660()) {
        self.control_ = static_cast<std::uint16_t>(word);
        return {};
      }
      break;
    case 0x30008:
      if (self.is_3660() && access.size == jit::memory::access_size::byte) {
        self.chip_select_ = static_cast<std::uint8_t>(word);
        return {};
      }
      break;
    case 0x30006:
      // The GT64010 boards drive this byte during CPU clock calibration.
      if (!self.is_3660() && access.size == jit::memory::access_size::byte) {
        self.board_output_ = static_cast<std::uint8_t>(word);
        return {};
      }
      break;
    default:
      break;
    }
    return std::unexpected(jit::memory::device_error::bus);
  }
};
} // namespace dynamips::devices
