module;
#include <array>
#include <bit>
#include <cstdint>
#include <expected>
#include <span>
#include <dynamips/macros.h>
export module devices.c7200_midplane;
import jit.devices;
import jit.memory;
import devices.c7200_environment;
import devices.serial_eeprom;

export namespace dynamips::devices {
// Port adapter status, EEPROM pins and network interrupt aggregation.
class c7200_midplane {
public:
  explicit c7200_midplane(c7200_environment *environment = nullptr) noexcept
      : environment_(environment ? environment : &owned_environment_),
        endpoint_{this, read, write} {}

  c7200_midplane(const c7200_midplane &) = delete;
  fn operator=(const c7200_midplane &) -> c7200_midplane & = delete;

  fn descriptor() noexcept -> jit::devices::descriptor {
    using jit::devices::widths;
    return {&endpoint_,
            widths::byte | widths::half | widths::word,
            std::endian::big,
            {this,
             [](void *context) noexcept {
               static_cast<c7200_midplane *>(context)->reset();
             },
             nullptr,
             [](void *context, jit::devices::interrupt_line line) noexcept {
               let &self = *static_cast<c7200_midplane *>(context);
               self.interrupt_.update(false);
               self.interrupt_ = line;
               self.update_interrupt();
             }}};
  }
  fn reset() noexcept -> void {
    masks_ = {};
    status_ = {};
    for (let &eeprom : eeproms_)
      eeprom.reset();
    control_ = 0;
    pins_ = {0, 3};
    environment_->power_enabled = 3;
    update_interrupt();
  }

  fn set_eeprom(unsigned slot, std::span<const std::uint16_t> words) noexcept
      -> void {
    if (slot < eeproms_.size()) {
      eeproms_[slot] = nmc93c46{words};
      populated_[slot] = !words.empty();
    }
  }

  fn set_port_interrupt(unsigned slot, bool level) noexcept -> void {
    if (slot >= bays_.size())
      return;
    const let bay = bays_[slot];
    const let bit = 1u << bay.shift;
    if (level)
      status_[bay.group] |= bit;
    else
      status_[bay.group] &= ~bit;
    update_interrupt();
  }

private:
  struct bay_pins {
    unsigned group, shift, power_shift;
  };

  static constexpr std::array bays_{bay_pins{0, 0, 0},   bay_pins{0, 8, 8},
                                    bay_pins{1, 8, 12},  bay_pins{0, 24, 24},
                                    bay_pins{0, 16, 16}, bay_pins{1, 24, 28},
                                    bay_pins{1, 16, 20}};
  std::array<std::uint32_t, 2> masks_{}, status_{};
  std::array<nmc93c46, bays_.size()> eeproms_{
      nmc93c46{}, nmc93c46{}, nmc93c46{}, nmc93c46{},
      nmc93c46{}, nmc93c46{}, nmc93c46{}};
  std::array<bool, bays_.size()> populated_{};
  jit::devices::interrupt_line interrupt_{};
  std::uint32_t control_ = 0;
  std::array<std::uint32_t, 2> pins_{0, 3};
  c7200_environment owned_environment_{};
  c7200_environment *environment_;
  jit::memory::device endpoint_;

  static fn valid_size(jit::memory::access_size size) noexcept -> bool {
    using jit::memory::access_size;
    return size == access_size::byte || size == access_size::half ||
           size == access_size::word;
  }

  fn update_interrupt() noexcept -> void {
    interrupt_.update(((status_[0] & masks_[0]) | (status_[1] & masks_[1])) !=
                      0);
  }

  fn power_status() const noexcept -> std::uint32_t {
    std::uint32_t power = 6;
    for (std::size_t slot = 1; slot < bays_.size(); slot++)
      if (populated_[slot])
        power |= 6u << bays_[slot].power_shift;
    return power;
  }

  fn read_pins(unsigned group) const noexcept -> std::uint32_t {
    let value = pins_[group];
    for (std::size_t slot = 0; slot < bays_.size(); slot++) {
      const let bay = bays_[slot];
      if (bay.group != group || !(value & (2u << bay.shift)))
        continue;
      const let mask = 64u << bay.shift;
      value = (value & ~mask) | (eeproms_[slot].output() ? mask : 0);
    }
    return value;
  }

  fn write_pins(unsigned group, std::uint32_t word) noexcept -> void {
    pins_[group] = word;
    for (std::size_t slot = 0; slot < bays_.size(); slot++) {
      const let bay = bays_[slot];
      if (bay.group == group) {
        const let pins = word >> bay.shift;
        eeproms_[slot].write((pins & 2) != 0, (pins & 8) != 0,
                             (pins & 16) != 0);
      }
    }
  }

  static fn read(void *context, jit::memory::device_access access) noexcept
      -> std::expected<std::uint64_t, jit::memory::device_error> {
    if (!valid_size(access.size))
      return std::unexpected(jit::memory::device_error::unsupported_size);
    let &self = *static_cast<c7200_midplane *>(context);
    switch (access.address.value - 0x1e800000) {
    // Read while IOS builds its configuration; zero in the reference model.
    case 0x00:
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13:
      return self.status_[0];
    case 0x18:
    case 0x19:
    case 0x1a:
    case 0x1b:
      return self.status_[1];
    case 0x38:
    case 0x70:
    case 0x78:
    case 0x7b:
      return 0;
    case 0x20:
      return self.masks_[0];
    case 0x28:
      return self.masks_[1];
    case 0x40:
      return self.power_status() & 0x66666600;
    case 0x48:
      return 0xffffffffu;
    case 0x50:
      return self.power_status();
    case 0x58:
      return self.control_;
    case 0x60:
      return self.read_pins(0);
    case 0x68:
      return self.read_pins(1);
    default:
      return std::unexpected(jit::memory::device_error::bus);
    }
  }

  static fn write(void *context, jit::memory::device_access access,
                   std::uint64_t value) noexcept
      -> std::expected<void, jit::memory::device_error> {
    if (!valid_size(access.size))
      return std::unexpected(jit::memory::device_error::unsupported_size);
    let &self = *static_cast<c7200_midplane *>(context);
    const let word = static_cast<std::uint32_t>(value);
    switch (access.address.value - 0x1e800000) {
    case 0x20:
      self.masks_[0] = word;
      self.update_interrupt();
      return {};
    case 0x28:
      self.masks_[1] = word;
      self.update_interrupt();
      return {};
    case 0x58:
      self.control_ = word;
      return {};
    case 0x60:
      self.write_pins(0, word);
      return {};
    case 0x68:
      if ((word & 3) == 0)
        return std::unexpected(jit::memory::device_error::bus);
      self.write_pins(1, word);
      self.environment_->power_enabled = static_cast<std::uint8_t>(word & 3);
      return {};
    default:
      const let known = read(context, access);
      if (!known)
        return std::unexpected(known.error());
      return {};
    }
  }
};
} // namespace dynamips::devices
