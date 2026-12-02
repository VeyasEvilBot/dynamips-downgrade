module;

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <new>
#include <limits>
#include <span>
#include <chrono>
#include <memory>
#include <cstdint>
#include <exception>
#include <expected>
#include <utility>
#include <optional>
#include <print>
#include <string_view>
#include <system_error>
#include <variant>

#include <dynamips/macros.h>

export module boot.application;

import devices.c7200_iofpga;
import devices.rom_services;
import machine.firmware;
import machine.core;
import machine.c7200_router;
import machine.c3600_router;
import jit.memory;
import jit.dispatch;
import jit.amd64;
import jit.devices;
import host.console;

export namespace dynamips::boot {
// Guest blocks between host service boundaries. Interrupts are still taken
// between blocks and console polling stays capped at 1 kHz; larger slices let
// exact Count-wait batches and dispatch amortize per-slice host work.
inline constexpr std::size_t slice_blocks = 16384;

template <typename Drain>
fn flush_output(Drain &&drain,
                  dynamips::host::console_transport *transport = nullptr,
                  bool *blocked = nullptr, bool discard = false)
    -> std::expected<void, std::error_code> {
  for (const bool auxiliary : {false, true}) {
    FILE *stream = !auxiliary ? stdout : stderr;
    const let drained =
        drain(auxiliary,
              [stream, auxiliary, transport, blocked,
               discard](std::span<const std::byte> bytes) noexcept
                  -> std::expected<std::size_t, std::error_code> {
                if (auxiliary || discard)
                  return bytes.size();
                if (transport) {
                  const let count = transport->send(bytes);
                  if (blocked && count != bytes.size())
                    *blocked = true;
                  return count;
                }
                try {
                  std::print(stream, "{}",
                             std::string_view{
                                 reinterpret_cast<const char *>(bytes.data()),
                                 bytes.size()});
                  return bytes.size();
                } catch (const std::system_error &error) {
                  return std::unexpected(error.code());
                } catch (const std::bad_alloc &) {
                  return std::unexpected(
                      std::make_error_code(std::errc::not_enough_memory));
                }
              });
    if (!drained) {
      if (const let *cause =
              std::get_if<std::error_code>(&drained.error().cause))
        return std::unexpected(*cause);
      return std::unexpected(std::make_error_code(std::errc::protocol_error));
    }
    if (!transport && !discard && !auxiliary && *drained != 0 &&
        std::fflush(stream) != 0)
      return std::unexpected(std::error_code{errno, std::generic_category()});
  }
  return {};
}

// Without a transport, console output goes to stdout unless discarded.
template <typename Console>
fn flush_consoles(dynamips::devices::rom_services &services, Console &io,
                    dynamips::host::console_transport *transport = nullptr,
                    bool *blocked = nullptr, bool discard = false)
    -> std::expected<void, std::error_code> {
  const let rom = flush_output(
      [&services](bool auxiliary, let &&sink) {
        using dynamips::devices::rom_output;
        return services.drain(auxiliary ? rom_output::log : rom_output::console,
                              std::forward<decltype(sink)>(sink));
      },
      transport, blocked, discard);
  if (!rom)
    return std::unexpected(rom.error());
  return flush_output(
      [&io](bool auxiliary, let &&sink) {
        return io.drain(auxiliary, std::forward<decltype(sink)>(sink));
      },
      transport, blocked, discard);
}

// Service boundaries own all host I/O. Pending bytes stay in their source FIFO
// until the transport accepts them; slow readers suspend guest execution.
// Idle host polling is capped at 1 kHz; pending output bypasses that cadence.
template <typename Console>
fn service_console(dynamips::host::console_transport &transport,
                     dynamips::devices::rom_services &services, Console &io,
                     std::chrono::steady_clock::time_point &next_poll)
    -> std::expected<bool, std::error_code> {
  for (;;) {
    const let now = std::chrono::steady_clock::now();
    if (now >= next_poll || transport.pending_output()) {
      const let polled = transport.poll(
          std::chrono::milliseconds{transport.pending_output() ? 1 : 0});
      if (!polled)
        return std::unexpected(polled.error());
      next_poll = now + std::chrono::milliseconds{1};
    }
    if (transport.interrupted())
      return false;
    const let accepted = io.receive(transport.received());
    const let consumed = transport.consume_received(accepted);
    if (!consumed)
      return std::unexpected(consumed.error());
    bool blocked = false;
    const let flushed = flush_consoles(services, io, &transport, &blocked);
    if (!flushed)
      return std::unexpected(flushed.error());
    if (!blocked && transport.pending_output() == 0)
      return true;
  }
}

struct card_option {
  unsigned slot;
  std::string_view model;
};

struct udp_option {
  unsigned slot;
  std::uint16_t local_port;
  std::string_view remote_host;
  std::uint16_t remote_port;
};

struct options {
  // Null selects the ROM built into the library.
  const char *rom = nullptr;
  const char *ios = nullptr;
  std::optional<std::uint64_t> budget;
  bool dump_ir = false;
  bool stop_at_handoff = false;
  std::optional<std::string_view> console_path;
  bool dump_state = false;
  bool stdio_console = false;
  std::string_view platform = "c7200";
  std::string_view chassis{};
  std::uint32_t ram_megabytes = dynamips::c7200::base_ram_megabytes;
  std::span<const card_option> cards{};
  std::span<const udp_option> udp{};
};

} // namespace dynamips::boot

namespace {
namespace machine = dynamips::machine;
using dynamips::boot::flush_consoles;
using dynamips::boot::service_console;
using dynamips::boot::slice_blocks;

fn dump_console(dynamips::devices::c7200_iofpga &io) -> void {
  let &uart = *io.descriptor().endpoint;
  const let status = uart.read(
      uart.context,
      {{0x1e84042c}, std::endian::big, jit::memory::access_size::byte});
  if (status)
    std::println(stderr, "UART ISR={:#x}", *status);
}

fn dump_console(let &) -> void {}

fn dump_cpu(machine::instance &board, let &io,
              std::optional<std::uint64_t> fault_pc = {}) -> void {
  const let &cpu = board.cpu();
  const let code_pc = fault_pc.value_or(cpu.pc.value);
  std::println(stderr, "CPU PC={:#x} EPC={:#x} code PC={:#x}", cpu.pc.value,
               cpu.cop0.registers[14], code_pc);
  dump_console(io);
  std::println(stderr,
               "Stop Status={:#x} Cause={:#x} Count={:#x} Compare={:#x}",
               cpu.cop0.registers[12], cpu.cop0.registers[13],
               cpu.cop0.registers[9], cpu.cop0.registers[11]);
  for (unsigned i = 0; i < 32; i++)
    std::println(stderr, "r{}={:#x}", i, cpu.registers[i]);
  for (unsigned i = 0; i < 32; i++) {
    const let pc = code_pc - 64 + i * 4;
    const let word = board.memory().fetch<std::uint32_t>({pc});
    if (word)
      std::println(stderr, "{:#x}: {:#010x}", pc, *word);
  }
}

fn run_router(let &router, const char *rom_path, const char *ios_path,
                std::optional<std::uint64_t> budget, bool dump_ir,
                std::optional<std::string_view> console_path, bool dump_state,
                bool stdio_console) -> int {
  if (!router) {
    std::println(stderr, "boot: {}",
                 describe(router.error(), rom_path, ios_path));
    return 1;
  }
  let &services = (*router)->services();
  let &io = (*router)->io();
  machine::instance *board = &(*router)->board();
  const bool ios = (*router)->has_ios();
  std::unique_ptr<dynamips::host::console_transport> transport;
  if (console_path || stdio_console) {
    let listener =
        stdio_console
            ? dynamips::host::console_transport::terminal(true)
            : dynamips::host::console_transport::listen(*console_path, true);
    if (!listener) {
      std::println(stderr, "boot: cannot open console {}: {}",
                   console_path.value_or("stdio"), listener.error().message());
      return 1;
    }
    transport = std::move(*listener);
    if (console_path)
      std::println(stderr, "Console socket: {}", *console_path);
    else
      std::println(stderr, "Console: stdio; Ctrl-C goes to IOS, Ctrl-] exits.");
  }
  const let &model = board->model();
  std::uint64_t executed = 0;
  std::chrono::steady_clock::time_point next_console_poll{};
  for (;;) {
    if (transport && !transport->connected()) {
      const let polled = transport->poll(std::chrono::milliseconds{10});
      if (!polled) {
        std::println(stderr, "boot: console I/O failed: {}",
                     polled.error().message());
        return 1;
      }
      if (transport->interrupted())
        return 0;
      if (!transport->connected())
        continue;
    }
    const let result = (*router)->run_slice(
        budget ? *budget - executed : std::numeric_limits<std::uint64_t>::max(),
        slice_blocks, dump_ir);
    if (transport) {
      const let serviced =
          service_console(*transport, services, io, next_console_poll);
      if (!serviced) {
        std::println(stderr, "boot: console I/O failed: {}",
                     serviced.error().message());
        return 1;
      }
      if (!*serviced)
        return 0;
    } else if (const let flushed = flush_consoles(services, io); !flushed) {
      std::println(stderr, "boot: console output failed: {}",
                   flushed.error().message());
      return 1;
    }
    if (!result) {
      if (dump_state) {
        const let *guest =
            std::get_if<jit::dispatch_error>(&result.error().cause);
        dump_cpu(*board, io, guest ? std::optional{guest->pc} : std::nullopt);
      }
      if (const let *guest =
              std::get_if<jit::dispatch_error>(&result.error().cause)) {
        const let word = board->memory().fetch<std::uint32_t>({guest->pc});
        if (guest->code == jit::dispatch_error_code::translation && word) {
          std::println(stderr,
                       "boot: unsupported instruction {:#010x} at PC {:#x}",
                       *word, guest->pc);
        } else if (guest->code == jit::dispatch_error_code::execution) {
          std::println(stderr, "boot: {} at PC {:#x}",
                       jit::amd64::message({guest->execution}), guest->pc);
        } else if (guest->code == jit::dispatch_error_code::memory) {
          std::println(
              stderr,
              "boot blocked at PC {:#x} ({:#010x}): memory fault {} at {:#x} "
              "({} of {} bytes)",
              guest->pc, word.value_or(0),
              static_cast<unsigned>(guest->access.reason),
              guest->access.address.value,
              guest->access.access == jit::memory::access_kind::write ? "write"
                                                                      : "read",
              static_cast<unsigned>(guest->access.size));
          const let physical = machine::physical(guest->access.address.value);
          for (const let &window : model.windows)
            if (physical && *physical >= window.range.base.value &&
                *physical - window.range.base.value < window.range.size)
              std::println(stderr, "Device window: {}", window.name);
        } else if (guest->code == jit::dispatch_error_code::invalid_pc &&
                   !ios) {
          std::println(
              stderr,
              "boot: no IOS image loaded; pass --ios ELF to reach handoff");
        } else
          std::println(stderr, "boot blocked at PC {:#x}: dispatcher error {}",
                       guest->pc, static_cast<unsigned>(guest->code));
      } else {
        const let &device =
            std::get<jit::devices::service_error>(result.error().cause);
        std::println(stderr, "boot: device {} servicing failed: {}",
                     device.device.value, device.cause.message());
      }
      return 2;
    }
    if (budget)
      executed += result->instructions;
    if (dump_state && result->reason == jit::stop_reason::guest_exception)
      dump_cpu(*board, io, board->cpu().cop0.registers[14]);
    if (result->reason == jit::stop_reason::yielded ||
        result->reason == jit::stop_reason::guest_exception)
      continue;
    if (result->reason == jit::stop_reason::handoff ||
        result->reason == jit::stop_reason::completed)
      return 0;
    if (dump_ir || dump_state)
      dump_cpu(*board, io);
    std::println(
        stderr,
        "boot: instruction budget exhausted at PC {:#x}; increase --budget",
        board->cpu().pc.value);
    return 2;
  }
}
} // namespace

export namespace dynamips::boot {

fn run(const options &config) -> int {
  try {
    if (config.stdio_console && config.console_path) {
      std::println(stderr,
                   "boot: stdio and socket consoles are mutually exclusive");
      return 1;
    }
    const let mode = config.stop_at_handoff ? machine::boot_mode::handoff
                                            : machine::boot_mode::run;
    if (config.platform == "c3600") {
      using c3600::chassis;
      chassis model;
      if (config.chassis == "3620")
        model = chassis::c3620;
      else if (config.chassis.empty() || config.chassis == "3640")
        model = chassis::c3640;
      else if (config.chassis == "3660")
        model = chassis::c3660;
      else {
        std::println(stderr, "boot: invalid C3600 chassis: {}", config.chassis);
        return 1;
      }
      if (!config.cards.empty() || !config.udp.empty()) {
        std::println(stderr, "boot: C3600 network modules are not modeled");
        return 1;
      }
      let router = c3600::router::create({.image = config.ios,
                                           .rom = config.rom,
                                           .model = model,
                                           .boot = mode});
      return run_router(router, config.rom, config.ios, config.budget,
                        config.dump_ir, config.console_path, config.dump_state,
                        config.stdio_console);
    }
    if (config.platform != "c7200" || !config.chassis.empty()) {
      std::println(stderr, "boot: invalid platform or chassis: {} {}",
                   config.platform, config.chassis);
      return 1;
    }
    let router = c7200::router::create({.image = config.ios,
                                         .rom = config.rom,
                                         .ram_megabytes = config.ram_megabytes,
                                         .boot = mode});
    const let configuration_error = [&](const c7200::router_error &error) {
      std::println(stderr, "boot: {}",
                   c7200::describe(error, config.rom, config.ios));
      return 1;
    };
    if (router) {
      for (const let &card : config.cards)
        if (const let fitted = (*router)->add_card(card.slot, card.model);
            !fitted)
          return configuration_error(fitted.error());
      for (const let &link : config.udp)
        if (const let attached =
                (*router)->attach_udp(link.slot, 0, link.local_port,
                                      link.remote_host, link.remote_port);
            !attached)
          return configuration_error(attached.error());
    }
    return run_router(router, config.rom, config.ios, config.budget,
                      config.dump_ir, config.console_path, config.dump_state,
                      config.stdio_console);
  } catch (const std::exception &error) {
    std::println(stderr, "boot: {}", error.what());
    return 1;
  }
}
} // namespace dynamips::boot
