module;

#include <algorithm>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <variant>

#include <dynamips/macros.h>

export module machine.state_files;

import devices.nvram_filesystem;
import host_memory;

// Native router state files: a shared file mapping when a path is given,
// anonymous memory otherwise.
export namespace dynamips::machine {
struct state_error {
  std::variant<std::error_code, devices::nvram::error> cause;
};

[[nodiscard]] fn state_file(const char *path, std::size_t size,
                             unsigned char fill) noexcept
    -> std::expected<host::mapped_file, std::error_code> {
  if (path)
    return host::map_file(path, size, fill);
  let memory = host::map_zeroed(size);
  if (!memory)
    return std::unexpected(memory.error());
  if (fill)
    std::fill_n(memory->get(), size, fill);
  return host::mapped_file{std::move(*memory), size};
}

// NVRAM holding an IOS NVRAM filesystem.
class nvram_file {
public:
  // Absent configurations keep the stored ones.
  [[nodiscard]] static fn
  open(const char *path, std::size_t size, const devices::nvram::layout &shape,
       std::optional<std::span<const std::byte>> startup,
       std::optional<std::span<const std::byte>> private_config)
      -> std::expected<nvram_file, state_error> {
    let mapped = state_file(path, size, 0);
    if (!mapped)
      return std::unexpected(state_error{mapped.error()});
    nvram_file result{std::move(*mapped), shape};
    if (!startup && !private_config)
      return result;
    std::string old_startup, old_private;
    if (!startup || !private_config) {
      const let found = result.read(old_startup, old_private);
      if (!found)
        return std::unexpected(found.error());
    }
    const let written = devices::nvram::write(
        result.bytes(), shape,
        {startup ? *startup : std::as_bytes(std::span{old_startup}),
         private_config ? *private_config
                        : std::as_bytes(std::span{old_private})});
    if (!written)
      return std::unexpected(state_error{written.error()});
    return result;
  }

  fn bytes() const noexcept -> std::span<std::byte> {
    return std::as_writable_bytes(std::span{file_.data(), file_.size});
  }

  [[nodiscard]] fn flush() const noexcept -> std::error_code {
    return file_.flush();
  }

  // Returns false when NVRAM holds no configuration.
  [[nodiscard]] fn read(std::string &startup,
                         std::string &private_config) const
      -> std::expected<bool, state_error> {
    startup.clear();
    private_config.clear();
    const let found =
        devices::nvram::read(bytes(), shape_, [&](bool is_startup, char value) {
          (is_startup ? startup : private_config).push_back(value);
        });
    if (!found)
      return std::unexpected(state_error{found.error()});
    return *found;
  }

private:
  host::mapped_file file_;
  devices::nvram::layout shape_;

  nvram_file(host::mapped_file file, const devices::nvram::layout &shape)
      : file_(std::move(file)), shape_(shape) {}
};
} // namespace dynamips::machine
