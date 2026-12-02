module;

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include <dynamips/macros.h>

export module devices.nvram_filesystem;

// IOS NVRAM configuration layout (startup-config and private-config), as
// written by legacy common/fs_nvram.c. Compressed configurations are read as
// an unsupported format rather than decompressed.
export namespace dynamips::devices::nvram {
inline constexpr std::size_t sector_size = 0x400;

struct layout {
  // Bytes reserved for the ROM monitor before the filesystem.
  std::size_t rom_reserved = 0;
  // Guest address of the filesystem start for absolute headers; relative
  // headers store offsets.
  std::optional<std::uint32_t> absolute_base{};
  // Every filesystem byte occupies the low byte of a 32-bit word.
  bool scale4 = false;
  // The second half mirrors the first, as on C2691/C37xx.
  bool with_backup = false;
  // Padding between the startup and private configurations.
  std::uint32_t padding = 8;
  std::uint16_t unknown = 0x0c04;
};

enum class error { invalid_layout, no_space, unsupported_format, corrupt };

struct configs {
  std::span<const std::byte> startup;
  std::span<const std::byte> private_config;
};

namespace detail {
inline constexpr std::uint16_t filesystem_magic = 0xf0a5;
inline constexpr std::uint16_t startup_magic = 0xabcd;
inline constexpr std::uint16_t private_magic = 0xfedc;
inline constexpr std::uint16_t raw_format = 1;
inline constexpr std::size_t filesystem_header = 8;
inline constexpr std::size_t startup_header = 36;
inline constexpr std::size_t private_header = 16;
inline constexpr std::size_t normal_block = 0x20000;
inline constexpr std::size_t backup_block = 0x1c000;

class view {
public:
  [[nodiscard]] static fn open(std::span<std::byte> storage,
                                const layout &shape) noexcept
      -> std::expected<view, error> {
    if (shape.rom_reserved > storage.size() ||
        (shape.padding != 4 && shape.padding != 8))
      return std::unexpected(error::invalid_layout);
    let bytes = storage.subspan(shape.rom_reserved);
    std::size_t divisor = (shape.scale4 ? 4 : 1) * (shape.with_backup ? 2 : 1);
    if (bytes.size() < filesystem_header * divisor ||
        bytes.size() % (sector_size * divisor) != 0)
      return std::unexpected(error::invalid_layout);
    return view{bytes, shape, bytes.size() / divisor};
  }

  fn size() const noexcept -> std::size_t { return size_; }

  fn read8(std::size_t offset) const noexcept -> std::uint8_t {
    return static_cast<std::uint8_t>(bytes_[primary(offset)]);
  }

  fn write8(std::size_t offset, std::uint8_t value) const noexcept -> void {
    bytes_[primary(offset)] = std::byte{value};
    if (shape_.with_backup)
      bytes_[backup(offset)] = std::byte{value};
  }

  fn read16(std::size_t offset) const noexcept -> std::uint16_t {
    return static_cast<std::uint16_t>(read8(offset) << 8 | read8(offset + 1));
  }

  fn write16(std::size_t offset, std::uint16_t value) const noexcept -> void {
    write8(offset, static_cast<std::uint8_t>(value >> 8));
    write8(offset + 1, static_cast<std::uint8_t>(value));
  }

  fn read32(std::size_t offset) const noexcept -> std::uint32_t {
    return std::uint32_t{read16(offset)} << 16 | read16(offset + 2);
  }

  fn write32(std::size_t offset, std::uint32_t value) const noexcept -> void {
    write16(offset, static_cast<std::uint16_t>(value >> 16));
    write16(offset + 2, static_cast<std::uint16_t>(value));
  }

  fn address_of(std::size_t offset) const noexcept -> std::uint32_t {
    return shape_.absolute_base
               ? *shape_.absolute_base + static_cast<std::uint32_t>(offset)
               : static_cast<std::uint32_t>(offset - 8);
  }

  fn offset_of(std::uint32_t address) const noexcept
      -> std::optional<std::size_t> {
    const std::int64_t offset =
        shape_.absolute_base
            ? std::int64_t{address} - std::int64_t{*shape_.absolute_base}
            : std::int64_t{address} + 8;
    if (offset < 0 || static_cast<std::uint64_t>(offset) > size_)
      return std::nullopt;
    return static_cast<std::size_t>(offset);
  }

  fn padding_at(std::size_t offset) const noexcept -> std::size_t {
    return offset % 4 ? shape_.padding - offset % 4 : 0;
  }

  fn unknown() const noexcept -> std::uint16_t { return shape_.unknown; }

private:
  std::span<std::byte> bytes_;
  layout shape_;
  std::size_t size_;

  view(std::span<std::byte> bytes, const layout &shape,
       std::size_t size) noexcept
      : bytes_(bytes), shape_(shape), size_(size) {}

  fn shift() const noexcept -> unsigned { return shape_.scale4 ? 2 : 0; }

  fn primary(std::size_t offset) const noexcept -> std::size_t {
    if (shape_.with_backup && offset >= normal_block)
      offset += backup_block;
    return offset << shift();
  }

  fn backup(std::size_t offset) const noexcept -> std::size_t {
    const let base = size_ < normal_block ? size_ : normal_block;
    return (offset < backup_block ? base + offset : size_ + offset) << shift();
  }
};

inline fn update_checksum(const view &fs) noexcept -> void {
  const let field = filesystem_header + 4;
  fs.write16(field, 0);
  std::uint32_t sum = 0;
  std::size_t offset = filesystem_header;
  for (; offset + 1 < fs.size(); offset += 2)
    sum += fs.read16(offset);
  if (offset < fs.size())
    sum += std::uint32_t{fs.read8(offset)} << 8;
  while (sum >> 16)
    sum = (sum & 0xffff) + (sum >> 16);
  fs.write16(field, static_cast<std::uint16_t>(~sum));
}
} // namespace detail

// Replaces both configurations, formatting an empty filesystem first.
// Storage is the whole NVRAM device including the ROM reservation.
[[nodiscard]] inline fn write(std::span<std::byte> storage,
                               const layout &shape, configs values) noexcept
    -> std::expected<void, error> {
  using namespace detail;
  let opened = view::open(storage, shape);
  if (!opened)
    return std::unexpected(opened.error());
  const let &fs = *opened;
  const let startup_size = values.startup.size();
  const let private_size = values.private_config.size();
  std::size_t required = filesystem_header + startup_header + startup_size;
  const let padding = fs.padding_at(required);
  required += padding + private_header + private_size;
  if (required > fs.size() || startup_size > UINT32_MAX ||
      private_size > UINT32_MAX)
    return std::unexpected(error::no_space);
  if (fs.read16(6) != filesystem_magic) {
    for (std::size_t i = 0; i < fs.size(); i++)
      fs.write8(i, 0);
    fs.write16(6, filesystem_magic);
  }
  // Clear whole sectors previously used by configurations.
  std::size_t used = filesystem_header;
  if (fs.read16(used) == startup_magic) {
    used += fs.read32(used + 16);
    if (used % 4)
      used += 8 - used % 4;
    if (used + private_header <= fs.size() && fs.read16(used) == private_magic)
      used += fs.read32(used + 12);
  }
  if (used % sector_size)
    used += sector_size - used % sector_size;
  if (used > fs.size())
    used = fs.size();

  std::size_t offset = filesystem_header;
  const let startup_start = fs.address_of(offset + startup_header);
  const let startup_end =
      startup_start + static_cast<std::uint32_t>(startup_size);
  fs.write16(offset, startup_magic);
  fs.write16(offset + 2, raw_format);
  fs.write16(offset + 4, 0);
  fs.write16(offset + 6, fs.unknown());
  fs.write32(offset + 8, startup_start);
  fs.write32(offset + 12, startup_end);
  fs.write32(offset + 16, static_cast<std::uint32_t>(startup_size));
  for (std::size_t i = 20; i < startup_header; i++)
    fs.write8(offset + i, 0);
  offset += startup_header;
  for (const let value : values.startup)
    fs.write8(offset++, static_cast<std::uint8_t>(value));
  for (std::size_t i = 0; i < padding; i++)
    fs.write8(offset++, 0);
  const let private_start = startup_end + static_cast<std::uint32_t>(padding) +
                            static_cast<std::uint32_t>(private_header);
  fs.write16(offset, private_magic);
  fs.write16(offset + 2, raw_format);
  fs.write32(offset + 4, private_start);
  fs.write32(offset + 8,
             private_start + static_cast<std::uint32_t>(private_size));
  fs.write32(offset + 12, static_cast<std::uint32_t>(private_size));
  offset += private_header;
  for (const let value : values.private_config)
    fs.write8(offset++, static_cast<std::uint8_t>(value));
  for (; offset < used; offset++)
    fs.write8(offset, 0);
  update_checksum(fs);
  return {};
}

// Streams raw configuration bytes to sink(bool startup, char). Returns
// false when the NVRAM holds no configuration.
template <typename Sink>
[[nodiscard]] fn read(std::span<std::byte> storage, const layout &shape,
                       Sink &&sink) noexcept -> std::expected<bool, error> {
  using namespace detail;
  let opened = view::open(storage, shape);
  if (!opened)
    return std::unexpected(opened.error());
  const let &fs = *opened;
  if (fs.read16(6) != filesystem_magic ||
      fs.read16(filesystem_header) != startup_magic)
    return false;
  if (fs.read16(filesystem_header + 2) != raw_format)
    return std::unexpected(error::unsupported_format);
  const let start = fs.offset_of(fs.read32(filesystem_header + 8));
  const let length = fs.read32(filesystem_header + 16);
  if (!start || length > fs.size() - *start)
    return std::unexpected(error::corrupt);
  const let emit = [&](std::size_t from, std::size_t count, bool startup) {
    for (std::size_t i = 0; i < count; i++)
      sink(startup, static_cast<char>(fs.read8(from + i)));
  };
  emit(*start, length, true);
  std::size_t next = *start + length;
  next += fs.padding_at(next);
  if (next + private_header > fs.size() || fs.read16(next) != private_magic ||
      fs.read16(next + 2) != raw_format)
    return true;
  const let private_start = fs.offset_of(fs.read32(next + 4));
  const let private_length = fs.read32(next + 12);
  if (!private_start || private_length > fs.size() - *private_start)
    return std::unexpected(error::corrupt);
  emit(*private_start, private_length, false);
  return true;
}
} // namespace dynamips::devices::nvram
