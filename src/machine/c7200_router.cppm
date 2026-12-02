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

struct router_options {
  const char *image = nullptr;
  // Null selects the ROM built into the library.
  const char *rom = nullptr;
  std::uint32_t ram_megabytes = npe400.ram_bytes / (1024 * 1024);
  std::uint16_t configuration_register = c7200::configuration_register;
  machine::boot_mode boot = machine::boot_mode::run;
};

enum class router_issue { invalid_ram, invalid_pci_layout };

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
    const std::string_view path =
        error.rom ? (rom_path ? rom_path : "built-in ROM")
                  : (image_path ? image_path : "IOS image");
    if (firmware->host)
      return std::format("{}: {}", path, firmware->host.message());
    return std::format("{}: {} at section {}", path,
                       firmware::message(firmware->code), firmware->section);
  }
  if (const let *issue = std::get_if<router_issue>(&error.cause))
    return *issue == router_issue::invalid_ram
               ? "RAM size does not fit the NPE-400 memory map"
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
      text = "firmware entry or section does not fit the chassis RAM/ROM layout";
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
    if (options.ram_megabytes == 0 ||
        options.ram_megabytes > max_ram_megabytes)
      return std::unexpected(router_error{router_issue::invalid_ram});
    let rom = options.rom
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
    let flash = host::allocate_aligned(jit::memory::page_size,
                                       devices::bootflash::size);
    if (!flash)
      return std::unexpected(router_error{flash.error()});
    std::fill_n(flash->get(), devices::bootflash::size,
                static_cast<unsigned char>(0xff));
    std::unique_ptr<router> result{
        new (std::nothrow) router{options, ios ? ios->entry() : 0,
                                  ios ? ios->machine_id() : std::uint16_t{0},
                                  std::move(*flash)}};
    if (!result)
      return std::unexpected(router_error{
          std::make_error_code(std::errc::not_enough_memory)});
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

  [[nodiscard]] fn run_slice(std::uint64_t budget, std::size_t blocks,
                              bool dump_ir = false) noexcept
      -> std::expected<jit::dispatch_result, jit::execution_error> {
    return board_->run_slice(budget, blocks, dump_ir);
  }

private:
  bool has_ios_;
  devices::rom_services services_;
  std::array<std::byte, nvram_kibibytes * 1024> nvram_bytes_{};
  devices::byte_memory nvram_{{0x1e000000}, nvram_bytes_};
  host::owned_bytes flash_storage_;
  devices::bootflash flash_;
  devices::c7200_environment environment_;
  devices::c7200_midplane midplane_{&environment_};
  devices::c7200_iofpga io_{npe400_eeprom, vxr_eeprom, &environment_};
  devices::clpd6729 pcmcia_;
  devices::gt64120 controller_{{0x14000000}};
  std::unique_ptr<machine::instance> board_;

  router(const router_options &options, std::uint64_t ios_entry,
         std::uint16_t machine_id, host::owned_bytes flash) noexcept
      : has_ios_(ios_entry != 0),
        services_{{0x16000000},
                  {.nvram = {0xffffffffbe000000ULL},
                   .ios_entry = {ios_entry},
                   .elf_machine_id = machine_id,
                   .ram_megabytes = options.ram_megabytes,
                   .configuration_register = options.configuration_register,
                   .rom_megabytes = static_cast<std::uint32_t>(
                       npe400.rom.size / (1024 * 1024)),
                   .nvram_kibibytes = nvram_kibibytes,
                   .iomem_megabytes = 0}},
        flash_storage_(std::move(flash)),
        flash_{{0x1a000000},
               std::as_writable_bytes(std::span{
                   flash_storage_.get(), devices::bootflash::size})} {}
};
} // namespace dynamips::c7200
