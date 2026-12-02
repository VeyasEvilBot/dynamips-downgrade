#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <optional>
#include <print>
#include <span>
#include <string_view>
#include <system_error>
#include <variant>

#include <dynamips/macros.h>

import devices.c7200_midplane;
import devices.dec21140;
import devices.gt64120;
import host.udp;
import machine.c7200_router;
import jit.devices;
import jit.memory;

namespace {
namespace dev = dynamips::devices;
namespace mem = jit::memory;

fn require(bool good, std::string_view message) -> void {
  if (good)
    return;
  std::println(stderr, "Ethernet: {}", message);
  std::exit(1);
}

fn word(std::uint64_t address) -> mem::device_access {
  return {{address}, std::endian::big, mem::access_size::word};
}
fn get(mem::device &target, std::uint64_t address) -> std::uint64_t {
  const let result = target.read(target.context, word(address));
  require(result.has_value(), "read register");
  return *result;
}
fn put(mem::device &target, std::uint64_t address, std::uint32_t value)
    -> void {
  require(target.write(target.context, word(address), value).has_value(),
          "write register");
}

fn memory_bar() -> void {
  std::array<std::byte, mem::page_size> ram{};
  let memory = mem::address_space::create(ram, 0);
  require(memory.has_value(), "create DMA memory");
  dev::gt64120 controller{{0}};
  dev::dec21140 nic{**memory};
  const std::array bridges{
      dev::pci_bridge_definition{0, 7, dev::bridge_model::dec21150}};
  const std::array functions{nic.configuration(0, 7)};
  require(controller.configure_bridges(bridges).has_value() &&
              controller.configure_functions(functions).has_value(),
          "install function behind a PCI bridge");
  let &config = *controller.descriptor().endpoint;
  let &aperture = *controller.memory_descriptor().endpoint;
  const let select = [&](std::uint64_t address) {
    put(config, 0xcf8, static_cast<std::uint32_t>(address));
  };
  select(0x80050000);
  require(get(config, 0xcfc) == 0xffffffff, "secondary bus not assigned");
  select(0x80003818);
  put(config, 0xcfc, 0x00050504);
  select(0x80050000);
  require(get(config, 0xcfc) == 0x00091011, "find DEC21140 on secondary bus");
  select(0x80050014);
  put(config, 0xcfc, 0xffffffff);
  require(get(config, 0xcfc) == 0xffffff80, "BAR probe reports 128 bytes");
  constexpr std::uint64_t base = 0x48800000;
  put(config, 0xcfc, static_cast<std::uint32_t>(base + 0x3f));
  require(get(config, 0xcfc) == base &&
              !aperture.read(aperture.context, word(base)),
          "assigned BAR is aligned and initially disabled");
  select(0x80050004);
  put(config, 0xcfc, 6);
  require(get(aperture, base) == 0xfff80000, "assigned BAR reads CSR0");
  put(aperture, base + 48, 0x2002);
  require(get(aperture, base + 48) == 0x2002, "assigned BAR writes CSR6");
  select(0x80050014);
  put(config, 0xcfc, static_cast<std::uint32_t>(base + 128));
  require(!aperture.read(aperture.context, word(base)) &&
              get(aperture, base + 128 + 48) == 0x2002,
          "BAR reassignment moves the live registers");
  controller.reset();
  require(!aperture.read(aperture.context, word(base + 128)),
          "PCI reset disables the BAR");
}

fn galileo_dma() -> void {
  std::array<std::byte, 2 * mem::page_size> ram{};
  constexpr std::uint32_t bank = 0x20000000;
  let memory = mem::address_space::create(ram, 0, mem::backing_policy::tracked,
                                           {mem::page_size, {bank}});
  require(memory.has_value(), "create DMA banks");
  let &space = **memory;
  const std::array frame{std::byte{1}, std::byte{2}, std::byte{3},
                         std::byte{4}};
  require(space.write_physical({0x200}, frame).has_value(),
          "initialize DMA source");
  const let record = [&](std::uint32_t address,
                         std::array<std::uint32_t, 4> words) {
    if constexpr (std::endian::native == std::endian::big)
      for (let &value : words)
        value = std::byteswap(value);
    require(space.write_physical({address}, std::as_bytes(std::span{words}))
                .has_value(),
            "initialize little-endian DMA record");
  };
  record(0x100, {2, 0x200, bank + 0x100, 0x110});
  record(0x110, {2, 0x202, bank + 0x102, 0});
  bool interrupt = false;
  dev::gt64120 controller{{0}};
  controller.attach_dma_memory(space);
  const let device = controller.descriptor();
  device.lifecycle.connect_interrupt(
      device.lifecycle.context,
      {&interrupt, [](void *context, bool level) noexcept {
         *static_cast<bool *>(context) = level;
       }});
  let &registers = *device.endpoint;
  put(registers, 0xc1c, 0x10);
  put(registers, 0x830, 0x100);
  put(registers, 0x840, 0x3000);
  require(get(registers, 0x840) == 0x7000 && !interrupt,
          "DMA request remains active until the service boundary");
  require(controller.service().has_value() && get(registers, 0xc18) == 0x10 &&
              get(registers, 0x840) == 0 && interrupt,
          "DMA completion clears active status and asserts the masked IRQ");
  const let bytes = space.read_physical({bank + 0x100}, frame.size());
  require(bytes && std::ranges::equal(*bytes, frame),
          "chained DMA writes into supplemental RAM");
  put(registers, 0xc18, 0xffffffefu);
  require(!interrupt, "write-zero acknowledgement clears DMA IRQ");

  put(registers, 0x830, 0x80000000u);
  put(registers, 0x840, 0x3000);
  const let bad_record = controller.service();
  require(!bad_record && bad_record.error() == std::errc::bad_address,
          "an invalid descriptor address returns a typed DMA error");
}

fn midplane_interrupts() -> void {
  dev::c7200_midplane fpga;
  bool irq = false;
  const let description = fpga.descriptor();
  description.lifecycle.connect_interrupt(
      description.lifecycle.context,
      {&irq, [](void *context, bool level) noexcept {
         *static_cast<bool *>(context) = level;
       }});
  fpga.set_port_interrupt(1, true);
  fpga.set_port_interrupt(2, true);
  let &registers = *description.endpoint;
  constexpr std::uint64_t base = 0x1e800000;
  require(!irq && get(registers, base + 0x10) == 0x100 &&
              get(registers, base + 0x18) == 0x100,
          "masked port IRQs appear in the respective status groups");
  put(registers, base + 0x20, 0x100);
  put(registers, base + 0x28, 0x100);
  require(irq, "slot masks enable the CPU network interrupt");
  fpga.set_port_interrupt(1, false);
  require(irq, "other slot keeps CPU line asserted");
  fpga.set_port_interrupt(2, false);
  require(!irq, "clearing the final port lowers the CPU line");
}

struct link {
  std::array<std::byte, 26> frame{};
  unsigned attempts = 0;
  bool blocked = true, received = false, irq = false;
};

fn descriptor_rings() -> void {
  std::array<std::byte, 4 * mem::page_size> ram{};
  let memory = mem::address_space::create(ram, 0);
  require(memory.has_value(), "create DMA memory");
  let &space = **memory;
  link wire;
  for (std::size_t i = 0; i < wire.frame.size(); i++)
    wire.frame[i] = static_cast<std::byte>(i + 1);
  dev::dec21140 nic{space, {&wire, [](void *context, bool level) noexcept {
                              static_cast<link *>(context)->irq = level;
                            }}};
  nic.attach(
      {&wire,
       [](void *context, std::span<const std::byte> bytes) noexcept
           -> std::expected<bool, std::error_code> {
         let &state = *static_cast<link *>(context);
         state.attempts++;
         require(std::ranges::equal(bytes, state.frame), "DMA frame payload");
         return !state.blocked;
       },
       [](void *context, std::span<std::byte> bytes) noexcept
           -> std::expected<std::optional<std::size_t>, std::error_code> {
         let &state = *static_cast<link *>(context);
         if (state.received)
           return std::nullopt;
         state.received = true;
         std::ranges::copy(state.frame, bytes.begin());
         return state.frame.size();
       }});
  const let function = nic.configuration(0, 1);
  let &csr = *function.registers;
  const let dwrite = [&](std::uint32_t address,
                         std::array<std::uint32_t, 4> words) {
    if constexpr (std::endian::native == std::endian::little)
      for (let &value : words)
        value = std::byteswap(value);
    require(space.write_physical({address}, std::as_bytes(std::span{words}))
                .has_value(),
            "initialize descriptor");
  };
  const let status = [&](std::uint32_t address) {
    const let bytes = space.read_physical({address}, 4);
    require(bytes.has_value(), "read descriptor status");
    std::uint32_t result = 0;
    for (const let byte : *bytes)
      result = (result << 8) | std::to_integer<std::uint32_t>(byte);
    return result;
  };
  constexpr std::uint32_t own = 0x80000000;
  const let payload = std::span{wire.frame};
  require(space.write_physical({0x500}, payload.first<14>()).has_value() &&
              space.write_physical({0x600}, payload.subspan<14>()).has_value(),
          "initialize transmit buffers");
  dwrite(0x100, {own, 0x2100000e, 0x500, 0x120});
  dwrite(0x120, {0, 0xc200000c, 0x600, 0});
  put(csr, 32, 0x100);
  put(csr, 56, 0x180c1);
  put(csr, 48, 0x2000);
  require(nic.service().has_value() && wire.attempts == 0, "PCI DMA disabled");
  function.write(function.context, 4, 6);
  require(nic.service().has_value() && wire.attempts == 0 &&
              status(0x100) == own,
          "partial transmit chain retains ownership");
  dwrite(0x120, {own, 0xc200000c, 0x600, 0});
  require(nic.service().has_value() && wire.attempts == 1 &&
              status(0x100) == own && status(0x120) == own && !wire.irq,
          "blocked send retains all descriptors");
  wire.blocked = false;
  require(
      nic.service().has_value() && wire.attempts == 2 && status(0x100) == 0 &&
          status(0x120) == 0 && wire.irq,
      "successful chained transmit returns both descriptors and raises IRQ");
  put(csr, 40, 1);
  require(!wire.irq, "CSR5 acknowledge clears transmit IRQ");

  dwrite(0x200, {own, 0x01000010, 0x700, 0x220});
  dwrite(0x220, {0, 0x02002805, 0x800, 0x900});
  put(csr, 24, 0x200);
  put(csr, 48, 2);
  require(nic.service().has_value() && wire.received && status(0x200) == own,
          "receive waits for the full chain without returning ownership");
  dwrite(0x220, {own, 0x02002805, 0x800, 0x900});
  require(nic.service().has_value() && status(0x200) == 0x200 &&
              status(0x220) == 0x001e0500 && (get(csr, 40) & 0x40),
          "receive releases the chain with length, multicast and IRQ status");
  const let first = space.read_physical({0x700}, 16);
  const let second = space.read_physical({0x800}, 5);
  const let third = space.read_physical({0x900}, 5);
  require(first && second && third &&
              std::ranges::equal(*first, payload.first<16>()) &&
              std::ranges::equal(*second, payload.subspan<16, 5>()) &&
              std::ranges::equal(*third, payload.last<5>()),
          "receive copies to both buffers of the final descriptor");
}

fn chassis_slots() -> void {
  using namespace dynamips::c7200;
  let board = router::create({});
  require(board.has_value(), "create C7200 for card configuration");
  let &machine = **board;
  const let matches = [](const std::expected<void, router_error> &result,
                         router_issue issue) {
    return !result && std::get_if<router_issue>(&result.error().cause) &&
           std::get<router_issue>(result.error().cause) == issue;
  };
  require(matches(machine.add_card(0, "PA-FE-TX"),
                  router_issue::unsupported_card) &&
              matches(machine.add_card(7, "PA-FE-TX"),
                      router_issue::invalid_slot) &&
              matches(machine.attach_udp(1, 0, 0, "127.0.0.1", 1),
                      router_issue::empty_slot),
          "unsupported card, slot and attachment failures are typed");
  require(machine.add_card(0, "C7200-IO-FE").has_value(),
          "IO card fits slot zero");
  for (unsigned slot = 1; slot < 7; slot++)
    require(machine.add_card(slot, "PA-FE-TX").has_value(),
            "PA-FE-TX fits each expansion bay");
  require(
      matches(machine.add_card(1, "PA-FE-TX"), router_issue::occupied_slot) &&
          matches(machine.attach_udp(1, 1, 0, "127.0.0.1", 1),
                  router_issue::invalid_port),
      "duplicate slot and unsupported port failures are typed");
  require(machine.run_slice(1, 1).has_value(), "start the ROM");
  require(matches(machine.attach_udp(1, 0, 0, "127.0.0.1", 1),
                  router_issue::already_started),
          "slot setup is limited to before the first execution slice");
}

fn udp_datagrams() -> void {
  using asio::ip::udp;
  asio::io_context context;
  udp::socket peer{context, {asio::ip::address_v4::loopback(), 0}};
  const let transport = dynamips::host::udp_transport::open(
      0, "127.0.0.1", peer.local_endpoint().port());
  require(transport.has_value(), "open UDP endpoint");
  std::array<std::byte, 4> buffer{};
  const std::array first{std::byte{1}, std::byte{2}, std::byte{3}};
  const std::array second{std::byte{0xff}};
  const let pending = (*transport)->receive(buffer);
  require(pending && !*pending, "empty UDP poll returns backpressure");

  const let sent_first = (*transport)->send(first);
  const let sent_second = (*transport)->send(second);
  require(sent_first && *sent_first && sent_second && *sent_second,
          "send two UDP frames");
  udp::endpoint sender;
  peer.non_blocking(true);
  std::error_code error;
  const let received_first =
      peer.receive_from(asio::buffer(buffer), sender, 0, error);
  require(
      !error && received_first == first.size() &&
          std::ranges::equal(std::span{buffer}.first(received_first), first),
      "first UDP datagram contains precisely the frame");
  const let received_second =
      peer.receive_from(asio::buffer(buffer), sender, 0, error);
  require(!error && received_second == second.size() && buffer[0] == second[0],
          "second UDP datagram retains its boundary");

  require(peer.send_to(asio::buffer(first), sender) == first.size(),
          "reply from the connected peer");
  const let response = (*transport)->receive(buffer);
  require(response && *response == first.size() &&
              std::ranges::equal(std::span{buffer}.first<3>(), first),
          "UDP receive returns one intact frame");
  require(peer.send_to(asio::buffer(first), sender) == first.size(),
          "send oversized datagram");
  const let oversized = (*transport)->receive(std::span{buffer}.first<2>());
  require(!oversized && oversized.error() == std::errc::message_size,
          "UDP reports oversized frames");
}
} // namespace

fn main(int argc, char **argv) -> int {
  if (argc != 2)
    return 1;
  const std::string_view test{argv[1]};
  if (test == "pci") {
    memory_bar();
    galileo_dma();
    midplane_interrupts();
    chassis_slots();
  } else if (test == "rings") {
    descriptor_rings();
  } else if (test == "udp") {
    udp_datagrams();
  } else {
    return 1;
  }
  std::println("Ethernet {} passed", test);
}
