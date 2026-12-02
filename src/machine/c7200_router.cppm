module;

#include <algorithm>
#include <array>
#include <atomic>
#include <unistd.h>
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
import host.udp;
import devices.byte_memory;
import devices.bootflash;
import devices.c7200_environment;
import devices.c7200_iofpga;
import devices.c7200_midplane;
import devices.clpd6729;
import devices.dec21140;
import devices.gt64120;
import devices.nvram_filesystem;
import devices.rom_services;
import machine.c7200;
import machine.core;
import machine.firmware;
import machine.state_files;
import jit.dispatch;
import jit.execution;
import jit.memory;

export namespace dynamips::c7200 {
inline constexpr std::uint32_t max_ram_megabytes = 512;
inline constexpr std::uint32_t base_ram_megabytes = 256;
inline constexpr std::size_t mebibyte = 1024 * 1024;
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

enum class router_issue {
  invalid_ram,
  invalid_pci_layout,
  invalid_config,
  invalid_slot,
  invalid_port,
  unsupported_card,
  occupied_slot,
  empty_slot,
  occupied_port,
  already_started
};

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
  if (const let *issue = std::get_if<router_issue>(&error.cause)) {
    switch (*issue) {
    case router_issue::invalid_ram:
      return "RAM size does not fit the NPE-400 memory map";
    case router_issue::invalid_pci_layout:
      return "invalid built-in PCI configuration";
    case router_issue::invalid_config:
      return "configuration does not fit the NVRAM filesystem";
    case router_issue::invalid_slot:
      return "slot is outside the C7200 slot range 0–6";
    case router_issue::invalid_port:
      return "the card has only port 0";
    case router_issue::unsupported_card:
      return "card model is unsupported in this slot";
    case router_issue::occupied_slot:
      return "slot already contains a card";
    case router_issue::empty_slot:
      return "slot does not contain a card";
    case router_issue::occupied_port:
      return "UDP is already attached to this port";
    case router_issue::already_started:
      return "configure cards and ports before running the router";
    }
  }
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

  ~router() { controller_.disconnect_devices(); }

  [[nodiscard]] static fn create(const router_options &options) noexcept
      -> std::expected<std::unique_ptr<router>, router_error> {
    if (options.ram_megabytes == 0 || options.ram_megabytes > max_ram_megabytes)
      return std::unexpected(router_error{router_issue::invalid_ram});
    let rom = firmware::read_boot_rom(options.rom);
    if (!rom)
      return std::unexpected(router_error{rom.error(), true});
    std::optional<firmware::image> ios;
    if (options.image) {
      let loaded = firmware::image::read(options.image);
      if (!loaded)
        return std::unexpected(router_error{loaded.error()});
      ios.emplace(std::move(*loaded));
    }
    let flash = machine::state_file(options.bootflash_path,
                                     devices::bootflash::size, 0xff);
    if (!flash)
      return std::unexpected(router_error{flash.error()});
    let nvram_file = machine::nvram_file::open(
        options.nvram_path, nvram_bytes, nvram_layout, options.startup_config,
        options.private_config);
    if (!nvram_file)
      return std::unexpected(state_failure(nvram_file.error()));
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
        machine::attachment{gt64120, result->controller_.descriptor(), 4},
        machine::attachment{rom_services, result->services_.descriptor()},
        machine::attachment{nvram, result->nvram_.descriptor()},
        machine::attachment{midplane_fpga, result->midplane_.descriptor(), 2},
        machine::attachment{io_fpga, result->io_.descriptor(), 5},
        machine::attachment{pci_io, result->pcmcia_.descriptor()},
        machine::attachment{pci_memory,
                            result->controller_.memory_descriptor()},
        machine::attachment{bootflash, result->flash_.descriptor()}};
    let model = npe400;
    const let base_ram = std::min(options.ram_megabytes, base_ram_megabytes);
    model.ram_bytes = base_ram * mebibyte;
    model.supplemental_ram = {{0x20000000},
                              (options.ram_megabytes - base_ram) * mebibyte};
    let board = machine::instance::create(model, *rom, ios ? &*ios : nullptr,
                                           attachments, options.boot);
    if (!board)
      return std::unexpected(router_error{board.error()});
    result->board_ = std::move(*board);
    result->controller_.attach_dma_memory(result->board_->memory());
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
    let found = nvram_storage_.read(startup, private_config);
    if (!found)
      return std::unexpected(state_failure(found.error()));
    return *found;
  }

  // Slot 0 takes C7200-IO-FE. PA-FE-TX fits bays 1–6. Mount cards and
  // attach their endpoints before running the first slice.
  [[nodiscard]] fn add_card(unsigned slot, std::string_view model) noexcept
      -> std::expected<void, router_error> {
    if (started_)
      return std::unexpected(router_error{router_issue::already_started});
    if (slot >= slots_.size())
      return std::unexpected(router_error{router_issue::invalid_slot});
    if (model != (slot == 0 ? "C7200-IO-FE" : "PA-FE-TX"))
      return std::unexpected(router_error{router_issue::unsupported_card});
    if (slots_[slot])
      return std::unexpected(router_error{router_issue::occupied_slot});
    slots_[slot].reset(new (std::nothrow)
                           ethernet_slot{board_->memory(), midplane_, slot});
    if (!slots_[slot])
      return std::unexpected(
          router_error{std::make_error_code(std::errc::not_enough_memory)});
    std::array<devices::pci_function, 8> functions{pcmcia_.configuration()};
    std::size_t count = 1;
    for (std::size_t i = 0; i < slots_.size(); i++) {
      if (!slots_[i])
        continue;
      const let bridge = slot_bridges[i];
      functions[count++] =
          slots_[i]->nic.configuration(bridge.root, bridge.device);
    }
    const let configured =
        controller_.configure_functions(std::span{functions}.first(count));
    if (!configured) {
      slots_[slot].reset();
      return std::unexpected(router_error{router_issue::invalid_pci_layout});
    }
    midplane_.set_eeprom(slot, slot == 0 ? io_fe_eeprom : pa_fe_tx_eeprom);
    return {};
  }

  [[nodiscard]] fn
  attach_udp(unsigned slot, unsigned port, std::uint16_t local_port,
             std::string_view remote_host, std::uint16_t remote_port) noexcept
      -> std::expected<void, router_error> {
    if (started_)
      return std::unexpected(router_error{router_issue::already_started});
    if (slot >= slots_.size())
      return std::unexpected(router_error{router_issue::invalid_slot});
    if (port)
      return std::unexpected(router_error{router_issue::invalid_port});
    if (!slots_[slot])
      return std::unexpected(router_error{router_issue::empty_slot});
    let &card = *slots_[slot];
    if (card.udp)
      return std::unexpected(router_error{router_issue::occupied_port});
    let opened =
        host::udp_transport::open(local_port, remote_host, remote_port);
    if (!opened)
      return std::unexpected(router_error{opened.error()});
    card.udp = std::move(*opened);
    card.nic.attach(
        {card.udp.get(),
         [](void *context, std::span<const std::byte> bytes) noexcept {
           return static_cast<host::udp_transport *>(context)->send(bytes);
         },
         [](void *context, std::span<std::byte> bytes) noexcept {
           return static_cast<host::udp_transport *>(context)->receive(bytes);
         }});
    return {};
  }

  [[nodiscard]] fn run_slice(std::uint64_t budget, std::size_t blocks,
                              bool dump_ir = false) noexcept
      -> std::expected<jit::dispatch_result, jit::execution_error> {
    started_ = true;
    return board_->run_slice(budget, blocks, dump_ir);
  }

private:
  struct ethernet_slot {
    devices::c7200_midplane &midplane;
    unsigned slot;
    std::unique_ptr<host::udp_transport> udp;
    devices::dec21140 nic;

    ethernet_slot(jit::memory::address_space &memory,
                  devices::c7200_midplane &target, unsigned index) noexcept
        : midplane(target), slot(index),
          nic(memory, {this, [](void *context, bool level) noexcept {
                         let &self = *static_cast<ethernet_slot *>(context);
                         self.midplane.set_port_interrupt(self.slot, level);
                       }}) {}
  };

  static constexpr std::array slot_bridges{npe400_bridges[0], npe400_bridges[1],
                                           npe400_bridges[4], npe400_bridges[2],
                                           npe400_bridges[5], npe400_bridges[3],
                                           npe400_bridges[6]};
  // Card identification words from common/dev_c7200_eth.c and cisco_eeprom.c.
  static constexpr std::array<std::uint16_t, 16> io_fe_eeprom{
      0x0183, 0x010e, 0xffff, 0xffff, 0x490b, 0x8c02, 0x0000, 0x0000,
      0x5000, 0x0000, 0x9812, 0x2800, 0x00ff, 0xffff, 0xffff, 0xffff};
  static constexpr std::array<std::uint16_t, 16> pa_fe_tx_eeprom{
      0x0111, 0x0102, 0xffff, 0xffff, 0x4906, 0x9804, 0x0000, 0x0000,
      0x6000, 0x0000, 0x9812, 0x1700, 0xffff, 0xffff, 0xffff, 0xffff};

  static fn midplane_image() noexcept
      -> std::array<std::uint16_t, vxr_eeprom.size()> {
    // IOS derives interface addresses from a 16-bit-aligned chassis base.
    static std::atomic<std::uint32_t> next_id{0};
    const let pid = static_cast<std::uint32_t>(::getpid());
    const let id = next_id.fetch_add(1, std::memory_order_relaxed);
    let words = vxr_eeprom;
    words[6] = static_cast<std::uint16_t>(0xca00u | ((pid >> 16) & 0xff));
    words[7] = static_cast<std::uint16_t>(pid);
    words[8] = static_cast<std::uint16_t>(id << 8);
    return words;
  }

  bool has_ios_;
  bool started_ = false;
  devices::rom_services services_;
  machine::nvram_file nvram_storage_;
  devices::byte_memory nvram_;
  host::mapped_file flash_storage_;
  devices::bootflash flash_;
  devices::c7200_environment environment_;
  devices::c7200_midplane midplane_{&environment_};
  const std::array<std::uint16_t, vxr_eeprom.size()> midplane_eeprom_ =
      midplane_image();
  devices::c7200_iofpga io_{npe400_eeprom, midplane_eeprom_, &environment_};
  devices::clpd6729 pcmcia_;
  devices::gt64120 controller_{{0x14000000}};
  std::unique_ptr<machine::instance> board_;
  std::array<std::unique_ptr<ethernet_slot>, slot_bridges.size()> slots_{};

  static fn state_failure(const machine::state_error &error) -> router_error {
    if (const let *host = std::get_if<std::error_code>(&error.cause))
      return router_error{*host};
    return router_error{router_issue::invalid_config};
  }

  router(const router_options &options, std::uint64_t ios_entry,
         std::uint16_t machine_id, host::mapped_file flash,
         machine::nvram_file nvram_file) noexcept
      : has_ios_(ios_entry != 0),
        services_{{0x16000000},
                  {.nvram = {0xffffffffbe000000ULL},
                   .ios_entry = {ios_entry},
                   .elf_machine_id = machine_id,
                   .ram_megabytes =
                       std::min(options.ram_megabytes, base_ram_megabytes),
                   .configuration_register = options.configuration_register,
                   .rom_megabytes = static_cast<std::uint32_t>(npe400.rom.size /
                                                               (1024 * 1024)),
                   .nvram_kibibytes = nvram_kibibytes,
                   .iomem_megabytes =
                       options.ram_megabytes -
                       std::min(options.ram_megabytes, base_ram_megabytes)}},
        nvram_storage_(std::move(nvram_file)),
        nvram_{{0x1e000000}, nvram_storage_.bytes()},
        flash_storage_(std::move(flash)),
        flash_{{0x1a000000},
               std::as_writable_bytes(std::span{flash_storage_.data(),
                                                devices::bootflash::size})} {}
};
} // namespace dynamips::c7200
