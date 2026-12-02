module;
#include <array>
#include <optional>
#include <system_error>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <dynamips/macros.h>
export module devices.gt64120;
import jit.devices;
import jit.memory;

export namespace dynamips::devices {
enum class bridge_model : std::uint16_t {
  dec21050 = 0x0001,
  dec21052 = 0x0021,
  dec21150 = 0x0023,
  dec21152 = 0x0024
};

struct pci_bridge_definition {
  std::uint8_t root;
  std::uint8_t device;
  bridge_model model;
};
enum class bridge_error { capacity, invalid_definition, duplicate_device };

// A 32-bit, non-prefetchable memory BAR. Probing leaves the decode address
// intact and reports the aperture size on configuration reads.
class pci_memory_bar {
public:
  explicit pci_memory_bar(std::uint32_t size) noexcept : mask_(~(size - 1)) {}

  fn read() const noexcept -> std::uint32_t {
    return probing_ ? mask_ : base_;
  }
  fn write(std::uint32_t value) noexcept -> void {
    probing_ = value == UINT32_MAX;
    if (!probing_)
      base_ = value & mask_;
  }
  fn offset(jit::memory::device_access access) const noexcept
      -> std::optional<std::uint64_t> {
    const let size = std::uint64_t{~mask_} + 1;
    const let address = access.address.value;
    if (!base_ || address < base_ || address - base_ >= size ||
        static_cast<unsigned>(access.size) > size - (address - base_))
      return std::nullopt;
    return address - base_;
  }

private:
  std::uint32_t mask_;
  std::uint32_t base_ = 0;
  bool probing_ = false;
};

struct pci_function {
  std::uint8_t root, bus, device, function;
  void *context;
  fn (*read)(void *, std::uint8_t) noexcept -> std::uint32_t;
  fn (*write)(void *, std::uint8_t, std::uint32_t) noexcept -> void;
  std::uint8_t parent_bridge = 0;
  fn (*decode)(void *, jit::memory::device_access) noexcept
      -> std::optional<std::uint64_t> = nullptr;
  jit::memory::device *registers = nullptr;
  jit::devices::hooks lifecycle{};
};
enum class pci_function_error {
  capacity,
  invalid_definition,
  duplicate_device
};

enum class galileo_model { gt64010, gt64120 };

// GT64120 startup registers and PCI host bridges.
class gt64120 {
public:
  explicit gt64120(jit::memory::physical_address base,
                   galileo_model model = galileo_model::gt64120) noexcept
      : base_(base), model_(model), endpoint_{this, read, write},
        pci_memory_{this, read_memory, write_memory} {}

  gt64120(const gt64120 &) = delete;
  fn operator=(const gt64120 &) -> gt64120 & = delete;
  fn reset() noexcept -> void {
    bridge_config_ = {};
    pci_address_ = {};
    interrupt_mask_ = 0;
    device_decode_ = {};
    for (const let &function : std::span{functions_}.first(function_count_))
      if (const let &hook = function.lifecycle; hook.reset)
        hook.reset(hook.context);
  }

  // Configure while stopped; borrowed definitions outlive the controller.
  [[nodiscard]] fn
  configure_bridges(std::span<const pci_bridge_definition> definitions) noexcept
      -> std::expected<void, bridge_error> {
    if (definitions.size() > bridge_config_.size())
      return std::unexpected(bridge_error::capacity);
    for (std::size_t i = 0; i < definitions.size(); i++) {
      const let &value = definitions[i];
      if (value.root > 1 || value.device == 0 || value.device > 31 ||
          (value.model != bridge_model::dec21050 &&
           value.model != bridge_model::dec21052 &&
           value.model != bridge_model::dec21150 &&
           value.model != bridge_model::dec21152))
        return std::unexpected(bridge_error::invalid_definition);
      for (std::size_t j = 0; j < function_count_; j++) {
        const let &function = functions_[j];
        if (function.root == value.root && !function.parent_bridge &&
            function.bus == 0 && function.device == value.device &&
            function.function == 0)
          return std::unexpected(bridge_error::duplicate_device);
      }
      for (std::size_t j = 0; j < i; j++)
        if (definitions[j].root == value.root &&
            definitions[j].device == value.device)
          return std::unexpected(bridge_error::duplicate_device);
    }
    bridges_ = definitions;
    bridge_config_ = {};
    return {};
  }

  [[nodiscard]] fn
  configure_functions(std::span<const pci_function> definitions) noexcept
      -> std::expected<void, pci_function_error> {
    if (definitions.size() > functions_.size())
      return std::unexpected(pci_function_error::capacity);
    for (std::size_t i = 0; i < definitions.size(); i++) {
      const let &value = definitions[i];
      if (value.root > 1 || value.device > 31 || value.function > 7 ||
          !value.context || !value.read || !value.write ||
          (!value.bus && !value.parent_bridge && !value.device) ||
          (value.parent_bridge && value.bus) ||
          (value.decode != nullptr) != (value.registers != nullptr))
        return std::unexpected(pci_function_error::invalid_definition);
      bool parent_found = !value.parent_bridge;
      for (const let &bridge : bridges_) {
        if (value.root == bridge.root && value.parent_bridge == bridge.device)
          parent_found = true;
        if (!value.parent_bridge && value.bus == 0 && value.function == 0 &&
            value.root == bridge.root && value.device == bridge.device)
          return std::unexpected(pci_function_error::duplicate_device);
      }
      if (!parent_found)
        return std::unexpected(pci_function_error::invalid_definition);
      for (std::size_t j = 0; j < i; j++) {
        const let &other = definitions[j];
        if (value.root == other.root && value.bus == other.bus &&
            value.device == other.device && value.function == other.function &&
            value.parent_bridge == other.parent_bridge)
          return std::unexpected(pci_function_error::duplicate_device);
      }
    }
    for (std::size_t i = 0; i < definitions.size(); i++)
      functions_[i] = definitions[i];
    function_count_ = definitions.size();
    return {};
  }

  fn descriptor() noexcept -> jit::devices::descriptor {
    return {&endpoint_,
            jit::devices::widths::word,
            std::endian::little,
            {this,
             [](void *context) noexcept {
               static_cast<gt64120 *>(context)->reset();
             },
             [](void *context) noexcept {
               return static_cast<gt64120 *>(context)->service();
             }}};
  }

  fn memory_descriptor() noexcept -> jit::devices::descriptor {
    return {&pci_memory_, jit::devices::widths::word, std::endian::big};
  }

  fn service() noexcept -> std::expected<void, std::error_code> {
    for (const let &function : std::span{functions_}.first(function_count_))
      if (const let &hook = function.lifecycle; hook.service)
        if (const let result = hook.service(hook.context); !result)
          return result;
    return {};
  }

private:
  jit::memory::physical_address base_;
  galileo_model model_;
  std::array<std::uint32_t, 2> pci_address_{};
  std::uint32_t interrupt_mask_ = 0;
  std::array<std::uint32_t, 4> device_decode_{};
  std::span<const pci_bridge_definition> bridges_;
  std::array<std::array<std::uint32_t, 27>, 8> bridge_config_{};
  std::array<pci_function, 8> functions_{};
  std::size_t function_count_ = 0;
  jit::memory::device endpoint_, pci_memory_;

  struct decoded_bar {
    jit::memory::device *endpoint;
    std::uint64_t offset;
  };

  fn decode_memory(jit::memory::device_access access) const noexcept
      -> std::optional<decoded_bar> {
    std::optional<decoded_bar> decoded;
    for (const let &entry : std::span{functions_}.first(function_count_)) {
      if (!entry.decode)
        continue;
      if (const let offset = entry.decode(entry.context, access)) {
        if (decoded)
          return std::nullopt;
        decoded = {entry.registers, *offset};
      }
    }
    return decoded;
  }

  static fn read_memory(void *context,
                         jit::memory::device_access access) noexcept
      -> std::expected<std::uint64_t, jit::memory::device_error> {
    const let region = static_cast<gt64120 *>(context)->decode_memory(access);
    if (!region || !region->endpoint->read)
      return std::unexpected(jit::memory::device_error::bus);
    access.address.value = region->offset;
    return region->endpoint->read(region->endpoint->context, access);
  }

  static fn write_memory(void *context, jit::memory::device_access access,
                          std::uint64_t value) noexcept
      -> std::expected<void, jit::memory::device_error> {
    const let region = static_cast<gt64120 *>(context)->decode_memory(access);
    if (!region || !region->endpoint->write)
      return std::unexpected(jit::memory::device_error::bus);
    access.address.value = region->offset;
    return region->endpoint->write(region->endpoint->context, access, value);
  }

  fn selected_function(unsigned root) const noexcept -> const pci_function * {
    const let address = pci_address_[root];
    const let bus = (address >> 16) & 255;
    for (const let &entry : std::span{functions_}.first(function_count_)) {
      if (entry.root != root || entry.device != ((address >> 11) & 31) ||
          entry.function != ((address >> 8) & 7))
        continue;
      if (!entry.parent_bridge && entry.bus == bus)
        return &entry;
      if (entry.parent_bridge && bus)
        for (std::size_t i = 0; i < bridges_.size(); i++)
          if (bridges_[i].root == root &&
              bridges_[i].device == entry.parent_bridge &&
              ((bridge_config_[i][0x18 / 4] >> 8) & 255) == bus)
            return &entry;
    }
    return nullptr;
  }

  static fn bridge_writable(std::uint32_t reg) noexcept -> bool {
    switch (reg) {
    case 0x04:
    case 0x0c:
    case 0x18:
    case 0x1c:
    case 0x20:
    case 0x24:
    case 0x28:
    case 0x2c:
    case 0x30:
    case 0x3c:
    case 0x40:
    case 0x44:
    case 0x64:
      return true;
    default:
      return false;
    }
  }

  fn pci_read(unsigned root) const noexcept -> std::uint32_t {
    const let address = pci_address_[root];
    const let reg = address & 0xfc;
    if (const let *entry = selected_function(root))
      return entry->read(entry->context, static_cast<std::uint8_t>(reg));
    const let device = (address >> 11) & 31;
    if ((address & 0x00ff0700) != 0)
      return reg == 0 ? 0xffffffffu : 0;
    if (root == 0 && device == 0) {
      if (reg == 0)
        return model_ == galileo_model::gt64010 ? 0x014611ab : 0x462011ab;
      if (reg == 8)
        return model_ == galileo_model::gt64010 ? 0 : 0x03008005;
      return 0;
    }
    for (std::size_t i = 0; i < bridges_.size(); i++) {
      const let &bridge = bridges_[i];
      if (bridge.root != root || bridge.device != device)
        continue;
      if (reg == 0)
        return (static_cast<std::uint32_t>(bridge.model) << 16) | 0x1011u;
      if (reg == 8)
        return 0x06040000;
      if (reg == 0x0c)
        return 0x00010000 | bridge_config_[i][0x0c / 4];
      return bridge_writable(reg) ? bridge_config_[i][reg / 4] : 0;
    }
    return reg == 0 ? 0xffffffffu : 0;
  }
  fn pci_write(unsigned root, std::uint32_t value) noexcept -> void {
    const let address = pci_address_[root];
    const let reg = address & 0xfc;
    if (const let *entry = selected_function(root)) {
      entry->write(entry->context, static_cast<std::uint8_t>(reg), value);
      return;
    }
    if ((address & 0x00ff0700) || !bridge_writable(reg))
      return;
    const let device = (address >> 11) & 31;
    for (std::size_t i = 0; i < bridges_.size(); i++)
      if (bridges_[i].root == root && bridges_[i].device == device) {
        bridge_config_[i][reg / 4] = reg == 0x0c ? value & 0xffff : value;
        return;
      }
  }

  fn device_decode(std::uint64_t offset) noexcept -> std::uint32_t * {
    if (model_ != galileo_model::gt64120)
      return nullptr;
    switch (offset) {
    case 0x028: // Device chip-select 0–2 aggregate low/high decode.
      return &device_decode_[0];
    case 0x030:
      return &device_decode_[1];
    case 0x430: // Device chip-select 0 low/high decode.
      return &device_decode_[2];
    case 0x434:
      return &device_decode_[3];
    default:
      return nullptr;
    }
  }

  static fn read(void *context, jit::memory::device_access access) noexcept
      -> std::expected<std::uint64_t, jit::memory::device_error> {
    if (access.size != jit::memory::access_size::word)
      return std::unexpected(jit::memory::device_error::unsupported_size);
    let &self = *static_cast<gt64120 *>(context);
    const let offset = access.address.value - self.base_.value;
    if (self.model_ == galileo_model::gt64010 &&
        (offset == 0xcf0 || offset == 0xcf4))
      return std::unexpected(jit::memory::device_error::bus);
    if (let *decoded = self.device_decode(offset)) {
      return *decoded;
    }
    switch (offset) {
    // Decode-window setup retains the legacy read-zero/write-ignore behavior.
    case 0x048:
    case 0x050:
    case 0x058:
    case 0x060:
    case 0x080:
    case 0x088:
    case 0x090:
    case 0x098:
    case 0x0a0:
    case 0x0a8:
    case 0x0b0:
    case 0x0b8:
    case 0xc04:
    case 0xc10:
    case 0xc14:
    case 0xc24:
    case 0xc3c:
    case 0xc40:
    case 0xc48:
    case 0xc58:
    case 0xc80:
    case 0xc84:
    case 0xc88:
    case 0xc8c:
    case 0xc90:
    case 0xc94:
    case 0xca4:
    case 0xcbc:
    case 0xcc0:
    case 0xcc8:
    case 0xcd8:
    case 0x000:
    case 0x864:
    case 0x008:
    case 0x400:
    case 0x40c:
    case 0x410:
    case 0x41c:
    case 0xc18:
    case 0xc98:
    case 0xc9c:
      return 0;
    case 0x010:
    case 0x020:
    case 0x408:
    case 0x418:
      return 0x7f;
    case 0x018:
      return self.model_ == galileo_model::gt64010 ? 0x80 : 0x100;
    case 0x404:
    case 0x414:
      return 0xff;
    case 0xc08:
    case 0xc0c:
      return 0xfff;
    case 0xc00:
      return 0x8001;
    case 0xc1c:
      return self.interrupt_mask_;
    case 0xcf0:
      return self.pci_address_[1];
    case 0xcf4:
      return self.pci_read(1);
    case 0xcf8:
      return self.pci_address_[0];
    case 0xcfc:
      return self.pci_read(0);
    default:
      return std::unexpected(jit::memory::device_error::bus);
    }
  }

  static fn write(void *context, jit::memory::device_access access,
                   std::uint64_t value) noexcept
      -> std::expected<void, jit::memory::device_error> {
    if (access.size != jit::memory::access_size::word)
      return std::unexpected(jit::memory::device_error::unsupported_size);
    let &self = *static_cast<gt64120 *>(context);
    const let offset = access.address.value - self.base_.value;
    if (self.model_ == galileo_model::gt64010 &&
        (offset == 0xcf0 || offset == 0xcf4))
      return std::unexpected(jit::memory::device_error::bus);
    if (let *decoded = self.device_decode(offset)) {
      *decoded = static_cast<std::uint32_t>(value);
      return {};
    }
    switch (offset) {
    case 0x864:
      if (value != 0)
        return std::unexpected(jit::memory::device_error::bus);
      return {};
    case 0xc1c:
      self.interrupt_mask_ = static_cast<std::uint32_t>(value);
      return {};
    case 0xcf0:
      self.pci_address_[1] = static_cast<std::uint32_t>(value);
      return {};
    case 0xcf8:
      self.pci_address_[0] = static_cast<std::uint32_t>(value);
      return {};
    case 0xcf4:
      self.pci_write(1, static_cast<std::uint32_t>(value));
      return {};
    case 0xcfc:
      self.pci_write(0, static_cast<std::uint32_t>(value));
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
