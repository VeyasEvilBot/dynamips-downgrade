#include <bit>
#include <cstdlib>
#include <expected>
#include <print>
#include <string_view>
#include <dynamips/macros.h>

#include "expected_value.h"
import devices.c7200_iofpga;
import devices.c7200_midplane;
import devices.c7200_environment;
import jit.memory;
import jit.devices;

namespace {
namespace mem = jit::memory;
fn require(bool good, std::string_view message) -> void {
  if (!good) {
    std::println(stderr, "temperature test: {}", message);
    std::exit(1);
  }
}

struct serial_bus {
  dynamips::devices::c7200_iofpga io;
  mem::device &endpoint = *io.descriptor().endpoint;
  unsigned select = 0;

  fn write(unsigned offset, unsigned value) -> void {
    require(endpoint
                .write(endpoint.context,
                       {{0x1e840000 + offset},
                        std::endian::big,
                        mem::access_size::word},
                       value)
                .has_value(),
            "write FPGA sensor register");
  }
  fn read() -> unsigned {
    const let value =
        endpoint.read(endpoint.context,
                      {{0x1e84022c}, std::endian::big, mem::access_size::word});
    require(value.has_value(), "read FPGA sensor data");
    return static_cast<unsigned>(*value);
  }
  fn clock(bool high) -> void { write(0x20c, select | (high ? 16u : 0u)); }
  fn send(unsigned value, unsigned bits) -> void {
    for (unsigned i = 0; i < bits; i++) {
      clock(false);
      write(0x214, (value >> i) & 1);
      write(0x214, (value >> i) & 1);
      clock(true);
      clock(true);
    }
  }
  fn command(unsigned value, unsigned sensors = 1) -> void {
    write(0x20c, 16);
    select = sensors;
    clock(true);
    send(value, 8);
  }
  fn receive(unsigned bits, unsigned sensor = 0) -> unsigned {
    unsigned value = 0;
    for (unsigned i = 0; i < bits; i++) {
      clock(false);
      const let pins = read();
      require(read() == pins, "repeated MMIO reads do not shift sensor data");
      value |= ((pins >> sensor) & 1) << i;
      clock(true);
      require(read() == 15, "sensors release DQ while CLK is high");
    }
    return value;
  }
  fn reg(unsigned command, unsigned bits = 9, unsigned sensor = 0)
      -> unsigned {
    this->command(command, 1u << sensor);
    return receive(bits, sensor);
  }
};

fn protocol() -> void {
  serial_bus bus;
  require(bus.read() == 15, "deselected sensors release their data pins");
  require(bus.reg(0xac, 8) == 0x8a,
          "power-on DONE, CPU and reserved config bits");
  for (unsigned sensor = 0; sensor < 4; sensor++)
    require(
        bus.reg(0xaa, 16, sensor) == 44,
        "all four sensors report signed half-degree data with zero padding");
  bus.command(1, 2);
  bus.send(190, 16);
  require(bus.reg(0xa1, 16, 1) == 190 && bus.reg(0xa1) == 0,
          "threshold writes select independent sensors and ignore padding");
  bus.command(2);
  bus.send(492, 9);
  bus.command(0xee);
  require(bus.reg(0xa2) == 492 && (bus.reg(0xac, 8) & 0x60) == 0x40,
          "negative nine-bit thresholds compare as signed temperatures");
  bus.command(1);
  bus.send(120, 9);
  bus.command(2);
  bus.send(60, 9);
  bus.command(0xee);
  require((bus.reg(0xac, 8) & 0x60) == 0x60,
          "threshold alarm flags latch across conversions");
  bus.command(0x0c);
  bus.send(3, 8);
  require(bus.reg(0xac, 8) == 0x8b,
          "configuration writes clear sticky alarms while preserving DONE");
  bus.command(0xee);
  require(bus.reg(0xac, 8) == 0xab,
          "new conversion relatches the active low alarm");
  bus.command(0x0c);
  bus.send(255, 8);
  require(bus.reg(0xac, 8) == 0xab,
          "NVB and reserved configuration bits are not software writable");
  bus.command(0x22);
  const let counter = bus.reg(0xa0);
  const let slope = bus.reg(0xa9);
  require(counter == 12 && slope == 16 && 4 * (slope - counter) == slope,
          "high-resolution counter and slope describe the same 22 C ambient");
  bus.command(1);
  bus.send(255, 4);
  require(bus.reg(0xa1) == 120, "RST aborts incomplete threshold writes");
  bus.io.reset();
  require(bus.reg(0xa1) == 120 && bus.reg(0xa2) == 60 &&
              (bus.reg(0xac, 8) & 3) == 3 && bus.reg(0xa1, 9, 1) == 190,
          "board reset preserves sensor nonvolatile registers");
  bus.write(0x214, 1);
  bus.write(0x20c, 16);
  bus.select = 1;
  bus.clock(true);
  for (unsigned i = 0; i < 8; i++) {
    bus.clock(false);
    if (i)
      bus.write(0x214, 0);
    bus.clock(true);
  }
  bus.send(70, 9);
  require(bus.reg(0xa1) == 70,
          "DQ driven before RST remains latched across deselection");
  bus.command(0xaa, 15);
  bus.clock(false);
  require(bus.read() == 0,
          "all four selected sensors drive the first temperature bit");
  require(!bus.endpoint.read(
              bus.endpoint.context,
              {{0x1e840230}, std::endian::big, mem::access_size::word}),
          "unimplemented neighboring registers still fail");
}
fn environment_inputs() -> void {
  dynamips::devices::c7200_environment environment;
  environment.positive_12 = 111;
  dynamips::devices::c7200_iofpga io{{}, {}, &environment};
  dynamips::devices::c7200_midplane midplane{&environment};
  let &adc = *io.descriptor().endpoint;
  let &power = *midplane.descriptor().endpoint;
  const mem::device_access mux{
      {0x1e840214}, std::endian::big, mem::access_size::word};
  const mem::device_access sample{
      {0x1e840257}, std::endian::big, mem::access_size::byte};
  const let select = [&](unsigned value) {
    require(adc.write(adc.context, mux, value).has_value(),
            "select ADC channel");
  };
  select(8);
  for (unsigned i = 0; i < 9; i++)
    require(value_equals(adc.read(adc.context, sample), 111),
            "ADC exposes configured raw input throughout the nine-sample read");
  require(power
              .write(power.context,
                     {{0x1e800068}, std::endian::big, mem::access_size::word},
                     1)
              .has_value(),
          "disable second supply through midplane");
  select(0);
  require(value_equals(adc.read(adc.context, sample), 127),
          "first supply remains active");
  select(2);
  require(value_equals(adc.read(adc.context, sample), 0),
          "disabled supply has no ADC voltage");
  midplane.reset();
  require(value_equals(adc.read(adc.context, sample), 127),
          "midplane reset restores supply enables");
  select(4);
  environment.positive_3v3 = 0;
  require(value_equals(adc.read(adc.context, sample), 0),
          "faulted rail is observable rather than normalized");
  select(6);
  require(!adc.read(adc.context, sample),
          "unmodeled ADC channels remain unsupported");
  require(!adc.read(adc.context,
                    {{0x1e840254}, std::endian::big, mem::access_size::word}) &&
              !adc.write(adc.context, sample, 0),
          "neighboring unmodeled ports and ADC writes fail");
}
} // namespace

fn main() -> int {
  protocol();
  environment_inputs();
  std::println("temperature: four sensors, clock edges, thresholds, config, "
               "reset and padding passed");
}
