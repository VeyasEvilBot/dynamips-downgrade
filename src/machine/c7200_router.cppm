module;

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <variant>

#include <dynamips/macros.h>

export module machine.c7200_router;

import host_memory;
import devices.byte_memory;
import devices.bootflash;
import devices.c7200_environment;
import devices.c7200_iofpga;
import devices.c7200_midplane;
import devices.clpd6729;
import devices.gt64120;
import devices.nvram_filesystem;
import devices.rom_services;
import machine.c7200;
import machine.core;
import machine.firmware;
import jit.dispatch;
import jit.execution;
import jit.memory;

namespace {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
constexpr unsigned char builtin_rom[] = {
#embed "../../stable/mips64_microcode"
};
#pragma clang diagnostic pop
} // namespace

export namespace dynamips::c7200 {
// RAM ends below the first device window (GT64120 at 0x14000000).
inline constexpr std::uint32_t max_ram_megabytes = 0x14000000 / (1024 * 1024);
inline constexpr std::uint32_t nvram_kibibytes = 128;
inline constexpr std::size_t nvram_bytes = nvram_kibibytes * 1024;

// From legacy dev_c7200.c: the ROM keeps the first 2 KiB and IOS headers
// carry absolute addresses.
inline constexpr devices::nvram::layout nvram_layout{
    .rom_reserved = 2048, .absolute_base = 0x1e000000 + 2048, .padding = 4};

struct router_options {
  const char *image = nullptr;
  // Null selects the ROM built into the library.
  const char *rom = nullptr;
  std::uint32_t ram_megabytes = npe400.ram_bytes / (1024 * 1024);
  std::uint16_t configuration_register = c7200::configuration_register;
  machine::boot_mode boot = machine::boot_mode::run;
  // State files; null keeps NVRAM and bootflash in memory only.
  const char *nvram_path = nullptr;
  const char *bootflash_path = nullptr;
  // Absent keeps the configuration already stored in NVRAM.
  std::optional<std::span<const std::byte>> startup_config{};
  std::optional<std::span<const std::byte>> private_config{};
};

enum class router_issue { invalid_ram, invalid_pci_layout, invalid_config };

struct router_error {
  std::variant<router_issue, firmware::error, machine::setup_error,
               std::error_code>
      cause;
  // Firmware errors name the file that failed.
  bool rom = false;
};

fn describe(const router_error &error, const char *rom_path,
              const char *image_path) -> std::string {
  if (const let *firmware = std::get_if<firmware::error>(&error.cause)) {
    const std::string_view path = error.rom
                                      ? (rom_path ? rom_path : "built-in ROM")
                                      : (image_path ? image_path : "IOS image");
    if (firmware->host)
      return std::format("{}: {}", path, firmware->host.message());
    return std::format("{}: {} at section {}", path,
                       firmware::message(firmware->code), firmware->section);
  }
  if (const let *issue = std::get_if<router_issue>(&error.cause))
    return *issue == router_issue::invalid_ram
               ? "RAM size does not fit the NPE-400 memory map"
           : *issue == router_issue::invalid_config
               ? "configuration does not fit the NVRAM filesystem"
               : "invalid built-in PCI configuration";
  if (const let *host = std::get_if<std::error_code>(&error.cause))
    return std::format("machine setup failed: {}", host->message());
  const let &setup = std::get<machine::setup_error>(error.cause);
  if (const let *cause = std::get_if<std::error_code>(&setup.cause))
    return std::format("machine setup failed: {}", cause->message());
  if (const let *kind = std::get_if<machine::setup_issue>(&setup.cause)) {
    std::string_view text = "machine setup failed";
    switch (*kind) {
    case machine::setup_issue::invalid_definition:
      text = "invalid chassis memory or device layout";
      break;
    case machine::setup_issue::invalid_attachment:
      text = "duplicate or invalid device attachment";
      break;
    case machine::setup_issue::invalid_firmware:
      text =
          "firmware entry or section does not fit the chassis RAM/ROM layout";
      break;
    case machine::setup_issue::boot_window_too_large:
      text = "ROM boot window exceeds the current dispatcher limit";
      break;
    }
    return std::format("{} (item {})", text, setup.item);
  }
  return std::format("machine setup failed (category {}, item {})",
                     setup.cause.index(), setup.item);
}

// Owns one NPE-400 chassis and its devices. Execution and device service
// belong to one caller at a time; console FIFOs are drained between slices.
class router {
public:
  router(const router &) = delete;
  fn operator=(const router &) -> router & = delete;

  [[nodiscard]] static fn create(const router_options &options) noexcept
      -> std::expected<std::unique_ptr<router>, router_error> {
    if (options.ram_megabytes == 0 || options.ram_megabytes > max_ram_megabytes)
      return std::unexpected(router_error{router_issue::invalid_ram});
    let rom =
        options.rom
            ? firmware::image::read(options.rom)
            : firmware::image::read(std::as_bytes(std::span{builtin_rom}));
    if (!rom)
      return std::unexpected(router_error{rom.error(), true});
    std::optional<firmware::image> ios;
    if (options.image) {
      let loaded = firmware::image::read(options.image);
      if (!loaded)
        return std::unexpected(router_error{loaded.error()});
      ios.emplace(std::move(*loaded));
    }
    let flash =
        state_file(options.bootflash_path, devices::bootflash::size, 0xff);
    if (!flash)
      return std::unexpected(router_error{flash.error()});
    let nvram_file = state_file(options.nvram_path, nvram_bytes, 0);
    if (!nvram_file)
      return std::unexpected(router_error{nvram_file.error()});
    if (options.startup_config || options.private_config) {
      const let stored = provision(
          std::as_writable_bytes(std::span{nvram_file->data(), nvram_bytes}),
          options.startup_config, options.private_config);
      if (!stored)
        return std::unexpected(router_error{stored.error()});
    }
    std::unique_ptr<router> result{
        new (std::nothrow) router{options, ios ? ios->entry() : 0,
                                  ios ? ios->machine_id() : std::uint16_t{0},
                                  std::move(*flash), std::move(*nvram_file)}};
    if (!result)
      return std::unexpected(
          router_error{std::make_error_code(std::errc::not_enough_memory)});
    if (!result->controller_.configure_bridges(npe400_bridges))
      return std::unexpected(router_error{router_issue::invalid_pci_layout});
    const std::array functions{result->pcmcia_.configuration()};
    if (!result->controller_.configure_functions(functions))
      return std::unexpected(router_error{router_issue::invalid_pci_layout});
    const std::array attachments{
        machine::attachment{gt64120, result->controller_.descriptor()},
        machine::attachment{rom_services, result->services_.descriptor()},
        machine::attachment{nvram, result->nvram_.descriptor()},
        machine::attachment{midplane_fpga, result->midplane_.descriptor()},
        machine::attachment{io_fpga, result->io_.descriptor(), 5},
        machine::attachment{pci_io, result->pcmcia_.descriptor()},
        machine::attachment{bootflash, result->flash_.descriptor()}};
    let model = npe400;
    model.ram_bytes = std::size_t{options.ram_megabytes} * 1024 * 1024;
    let board = machine::instance::create(model, *rom, ios ? &*ios : nullptr,
                                           attachments, options.boot);
    if (!board)
      return std::unexpected(router_error{board.error()});
    result->board_ = std::move(*board);
    return result;
  }

  fn board() noexcept -> machine::instance & { return *board_; }
  fn services() noexcept -> devices::rom_services & { return services_; }
  fn io() noexcept -> devices::c7200_iofpga & { return io_; }
  fn has_ios() const noexcept -> bool { return has_ios_; }

  // Writes NVRAM and bootflash back to their state files.
  [[nodiscard]] fn flush() const noexcept -> std::error_code {
    if (const let error = nvram_storage_.flush())
      return error;
    return flash_storage_.flush();
  }

  // Copies the stored startup and private configurations.
  [[nodiscard]] fn read_config(std::string &startup,
                                std::string &private_config) const
      -> std::expected<bool, router_error> {
    startup.clear();
    private_config.clear();
    const let found = devices::nvram::read(
        std::as_writable_bytes(std::span{nvram_storage_.data(), nvram_bytes}),
        nvram_layout, [&](bool is_startup, char value) {
          (is_startup ? startup : private_config).push_back(value);
        });
    if (!found)
      return std::unexpected(router_error{router_issue::invalid_config});
    return *found;
  }

  [[nodiscard]] fn run_slice(std::uint64_t budget, std::size_t blocks,
                              bool dump_ir = false) noexcept
      -> std::expected<jit::dispatch_result, jit::execution_error> {
    return board_->run_slice(budget, blocks, dump_ir);
  }

private:
  bool has_ios_;
  devices::rom_services services_;
  host::mapped_file nvram_storage_;
  devices::byte_memory nvram_;
  host::mapped_file flash_storage_;
  devices::bootflash flash_;
  devices::c7200_environment environment_;
  devices::c7200_midplane midplane_{&environment_};
  devices::c7200_iofpga io_{npe400_eeprom, vxr_eeprom, &environment_};
  devices::clpd6729 pcmcia_;
  devices::gt64120 controller_{{0x14000000}};
  std::unique_ptr<machine::instance> board_;

  static fn state_file(const char *path, std::size_t size,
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

  // Replaces the requested configurations and keeps the others.
  static fn provision(std::span<std::byte> storage,
                       std::optional<std::span<const std::byte>> startup,
                       std::optional<std::span<const std::byte>> private_config)
      -> std::expected<void, router_error> {
    std::string old_startup, old_private;
    if (!startup || !private_config) {
      const let found = devices::nvram::read(
          storage, nvram_layout, [&](bool is_startup, char value) {
            (is_startup ? old_startup : old_private).push_back(value);
          });
      if (!found)
        return std::unexpected(router_error{router_issue::invalid_config});
    }
    const let written = devices::nvram::write(
        storage, nvram_layout,
        {startup ? *startup : std::as_bytes(std::span{old_startup}),
         private_config ? *private_config
                        : std::as_bytes(std::span{old_private})});
    if (!written)
      return std::unexpected(router_error{router_issue::invalid_config});
    return {};
  }

  router(const router_options &options, std::uint64_t ios_entry,
         std::uint16_t machine_id, host::mapped_file flash,
         host::mapped_file nvram_file) noexcept
      : has_ios_(ios_entry != 0),
        services_{{0x16000000},
                  {.nvram = {0xffffffffbe000000ULL},
                   .ios_entry = {ios_entry},
                   .elf_machine_id = machine_id,
                   .ram_megabytes = options.ram_megabytes,
                   .configuration_register = options.configuration_register,
                   .rom_megabytes = static_cast<std::uint32_t>(npe400.rom.size /
                                                               (1024 * 1024)),
                   .nvram_kibibytes = nvram_kibibytes,
                   .iomem_megabytes = 0}},
        nvram_storage_(std::move(nvram_file)),
        nvram_{{0x1e000000},
               std::as_writable_bytes(
                   std::span{nvram_storage_.data(), nvram_bytes})},
        flash_storage_(std::move(flash)),
        flash_{{0x1a000000},
               std::as_writable_bytes(std::span{flash_storage_.data(),
                                                devices::bootflash::size})} {}
};
} // namespace dynamips::c7200
