module;

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <dynamips/macros.h>

export module machine.c3600_router;

export import machine.c3600;
import devices.bootflash;
import devices.byte_memory;
import devices.c3600_iofpga;
import devices.clpd6729;
import devices.gt64120;
import devices.ns16552;
import devices.rom_services;
import host_memory;
import jit.devices;
import jit.dispatch;
import jit.execution;
import jit.memory;
import machine.core;
import machine.firmware;

export namespace dynamips::c3600 {
struct router_options {
  const char *image = nullptr;
  const char *rom = nullptr;
  chassis model = chassis::c3640;
  std::uint32_t ram_megabytes = default_ram_megabytes;
  std::uint16_t configuration_register = c3600::configuration_register;
  machine::boot_mode boot = machine::boot_mode::run;
};

enum class router_issue { invalid_chassis, invalid_ram, invalid_pci_layout };

struct router_error {
  std::variant<router_issue, firmware::error, machine::setup_error,
               std::error_code>
      cause;
  bool rom = false;
};

fn describe(const router_error &error, const char *rom_path,
              const char *image_path) -> std::string {
  if (const let *issue = std::get_if<router_issue>(&error.cause)) {
    switch (*issue) {
    case router_issue::invalid_chassis:
      return "invalid C3600 chassis";
    case router_issue::invalid_ram:
      return "RAM size does not fit the C3600 memory map";
    case router_issue::invalid_pci_layout:
      return "invalid C3600 PCI layout";
    }
  }
  if (const let *failure = std::get_if<firmware::error>(&error.cause)) {
    const std::string_view path = error.rom
                                      ? (rom_path ? rom_path : "built-in ROM")
                                      : (image_path ? image_path : "IOS image");
    if (failure->host)
      return std::format("{}: {}", path, failure->host.message());
    return std::format("{}: {} at section {}", path,
                       firmware::message(failure->code), failure->section);
  }
  if (const let *host = std::get_if<std::error_code>(&error.cause))
    return std::format("C3600 setup failed: {}", host->message());
  const let &setup = std::get<machine::setup_error>(error.cause);
  if (const let *host = std::get_if<std::error_code>(&setup.cause))
    return std::format("C3600 setup failed: {}", host->message());
  return std::format("C3600 setup failed (category {}, item {})",
                     setup.cause.index(), setup.item);
}

class router {
public:
  router(const router &) = delete;
  fn operator=(const router &) -> router & = delete;

  [[nodiscard]] static fn create(const router_options &options) noexcept
      -> std::expected<std::unique_ptr<router>, router_error> {
    const definition *model = nullptr;
    switch (options.model) {
    case chassis::c3620:
      model = &c3620;
      break;
    case chassis::c3640:
      model = &c3640;
      break;
    case chassis::c3660:
      model = &c3660;
      break;
    }
    if (!model)
      return std::unexpected(router_error{router_issue::invalid_chassis});
    if (options.ram_megabytes == 0 || options.ram_megabytes > max_ram_megabytes)
      return std::unexpected(router_error{router_issue::invalid_ram});
    let rom = firmware::read_boot_rom(options.rom);
    if (!rom)
      return std::unexpected(router_error{rom.error(), true});
    std::optional<firmware::image> ios;
    if (options.image) {
      let loaded = firmware::image::read(options.image, model->elf_id);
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
    std::unique_ptr<router> result{new (std::nothrow) router{
        *model, options, ios ? ios->entry() : 0, std::move(*flash)}};
    if (!result)
      return std::unexpected(
          router_error{std::make_error_code(std::errc::not_enough_memory)});
    const std::array functions{result->pcmcia_.configuration(0, 20)};
    if (!result->controller_.configure_bridges(model->bridges) ||
        !result->controller_.configure_functions(functions))
      return std::unexpected(router_error{router_issue::invalid_pci_layout});
    using jit::devices::widths;
    const jit::devices::descriptor bit_bucket_device{
        &result->bit_bucket_,
        widths::byte | widths::half | widths::word | widths::doubleword,
        std::endian::big};
    const std::array attachments{
        machine::attachment{galileo, result->controller_.descriptor()},
        machine::attachment{rom_services, result->services_.descriptor()},
        machine::attachment{io_fpga, result->fpga_.descriptor()},
        machine::attachment{duart, result->uart_.descriptor(), 5},
        machine::attachment{bit_bucket, bit_bucket_device},
        machine::attachment{nvram, result->nvram_.descriptor()},
        machine::attachment{bootflash, result->flash_.descriptor()},
        machine::attachment{pci_io, result->pcmcia_.descriptor()}};
    let board_model = model->machine;
    board_model.ram_bytes = std::size_t{options.ram_megabytes} * 1024 * 1024;
    let board = machine::instance::create(
        board_model, *rom, ios ? &*ios : nullptr, attachments, options.boot);
    if (!board)
      return std::unexpected(router_error{board.error()});
    result->board_ = std::move(*board);
    return result;
  }

  fn board() noexcept -> machine::instance & { return *board_; }
  fn services() noexcept -> devices::rom_services & { return services_; }
  fn io() noexcept -> devices::ns16552 & { return uart_; }
  fn has_ios() const noexcept -> bool { return has_ios_; }

  [[nodiscard]] fn run_slice(std::uint64_t budget, std::size_t blocks,
                              bool dump_ir = false) noexcept
      -> std::expected<jit::dispatch_result, jit::execution_error> {
    return board_->run_slice(budget, blocks, dump_ir);
  }

private:
  static constexpr std::size_t nvram_size = windows[nvram.value].range.size;

  bool has_ios_;
  devices::rom_services services_;
  std::array<std::byte, nvram_size> nvram_bytes_{};
  devices::byte_memory nvram_{windows[nvram.value].range.base, nvram_bytes_};
  devices::ns16552 uart_{windows[duart.value].range.base};
  host::owned_bytes flash_storage_;
  devices::bootflash flash_;
  devices::c3600_iofpga fpga_;
  devices::gt64120 controller_;
  devices::clpd6729 pcmcia_;
  jit::memory::device bit_bucket_{
      nullptr,
      [](void *, jit::memory::device_access) noexcept
          -> std::expected<std::uint64_t, jit::memory::device_error> {
        return 0;
      },
      [](void *, jit::memory::device_access, std::uint64_t) noexcept
          -> std::expected<void, jit::memory::device_error> { return {}; }};
  std::unique_ptr<machine::instance> board_;

  router(const definition &model, const router_options &options,
         std::uint64_t ios_entry, host::owned_bytes flash) noexcept
      : has_ios_(ios_entry != 0),
        services_{{0x16000000},
                  {.nvram = {machine::uncached_base +
                             windows[nvram.value].range.base.value},
                   .ios_entry = {ios_entry},
                   .elf_machine_id = model.elf_id,
                   .ram_megabytes = options.ram_megabytes,
                   .configuration_register = static_cast<std::uint16_t>(
                       options.configuration_register | 0x40),
                   .rom_megabytes = static_cast<std::uint32_t>(
                       model.machine.rom.size / (1024 * 1024)),
                   .nvram_kibibytes = nvram_size / 1024,
                   .smart_init_iomem = 5}},
        flash_storage_(std::move(flash)),
        flash_{windows[bootflash.value].range.base,
               std::as_writable_bytes(
                   std::span{flash_storage_.get(), devices::bootflash::size})},
        fpga_{windows[io_fpga.value].range.base, model.fpga_id, model.eeprom,
              flash_},
        controller_{windows[galileo.value].range.base, model.controller},
        pcmcia_{windows[pci_io.value].range.base, 0x4400,
                options.model == chassis::c3660
                    ? devices::pci_io_lane_order::sequential
                    : devices::pci_io_lane_order::reversed} {}
};
} // namespace dynamips::c3600
