module;

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

export module machine.c3600;

import machine.core;
import devices.gt64120;

namespace dynamips::c3600 {
export enum class chassis : std::uint16_t {
  c3620 = 3620,
  c3640 = 3640,
  c3660 = 3660
};

export inline constexpr std::array windows{
    machine::device_window{"galileo", {{0x14000000}, 0x1000}},
    machine::device_window{"rom-services", {{0x16000000}, 0x1000}},
    machine::device_window{"io-fpga", {{0x1e800000}, 0x40000}},
    machine::device_window{"ns16552", {{0x1e840000}, 0x1000}},
    machine::device_window{"bit-bucket", {{0x1ec00000}, 0xc00000}},
    machine::device_window{"nvram", {{0x1fe00000}, 128 * 1024}},
    machine::device_window{"bootflash", {{0x30000000}, 8 * 1024 * 1024}},
    machine::device_window{"pci-io", {{0x100000000ULL}, 0x5000}}};

export inline constexpr machine::window_id galileo{0};
export inline constexpr machine::window_id rom_services{1};
export inline constexpr machine::window_id io_fpga{2};
export inline constexpr machine::window_id duart{3};
export inline constexpr machine::window_id bit_bucket{4};
export inline constexpr machine::window_id nvram{5};
export inline constexpr machine::window_id bootflash{6};
export inline constexpr machine::window_id pci_io{7};

export inline constexpr std::uint32_t default_ram_megabytes = 128;
export inline constexpr std::uint32_t max_ram_megabytes =
    0x14000000 / (1024 * 1024);
export inline constexpr std::uint16_t configuration_register = 0x2102;

inline constexpr machine::cpu_definition r4700{
    "R4700", 0x2112, {0xffffffffbfc00000ULL}, {0xffffffff80004000ULL}};
inline constexpr machine::cpu_definition r5271{
    "R5271", 0x2812, {0xffffffffbfc00000ULL}, {0xffffffff80004000ULL}};

// Motherboard EEPROM images and bridge wiring from the legacy C3600 model
// by Christophe Fillot. Unprogrammed EEPROM addresses read as all ones.
inline constexpr std::uint16_t eeprom_3620[]{
    0x0001, 0x0000, 0x0000, 0x0000, 0x0AFF, 0x7318, 0x5011, 0x0020,
    0xFF10, 0x45C5, 0xA0FF, 0x9904, 0x19FF, 0xFFFF, 0xFFFF, 0x0002};
inline constexpr std::uint16_t eeprom_3640[]{
    0x0001, 0x0000, 0x0000, 0x0000, 0x0AFF, 0x7316, 0x8514, 0x0040,
    0xFF10, 0x45C5, 0xA1FF, 0x0102, 0x22FF, 0xFFFF, 0xFFFF, 0x0002};
inline constexpr std::uint16_t eeprom_3660[]{
    0x04FF, 0x4000, 0xC841, 0x0100, 0xC046, 0x0320, 0x0012, 0x8402, 0x4243,
    0x3080, 0x0000, 0x0000, 0x0202, 0xC18B, 0x4841, 0x4430, 0x3434, 0x3431,
    0x3135, 0x4A03, 0x0081, 0x0000, 0x0000, 0x0400, 0xC28B, 0x4654, 0x5830,
    0x3934, 0x3557, 0x304D, 0x59C3, 0x0600, 0x044D, 0x0EC2, 0xD043, 0x0070,
    0xC408, 0x0000, 0x0000, 0x0000, 0x0000, 0x851C, 0x0A5B, 0x0201, 0x06FF};

inline constexpr devices::pci_bridge_definition bridges_3640[]{
    {0, 2, devices::bridge_model::dec21052},
    {0, 3, devices::bridge_model::dec21052}};
inline constexpr devices::pci_bridge_definition bridges_3660[]{
    {1, 2, devices::bridge_model::dec21152},
    {1, 3, devices::bridge_model::dec21152},
    {1, 4, devices::bridge_model::dec21152},
    {1, 5, devices::bridge_model::dec21152},
    {1, 6, devices::bridge_model::dec21152},
    {1, 7, devices::bridge_model::dec21152}};

export struct definition {
  machine::definition machine;
  std::uint16_t elf_id;
  std::uint8_t fpga_id;
  devices::galileo_model controller;
  std::span<const std::uint16_t> eeprom;
  std::span<const devices::pci_bridge_definition> bridges;
};

export inline constexpr definition c3620{{"c3620",
                                          r4700,
                                          128 * 1024 * 1024,
                                          {{0x1fc00000}, 2 * 1024 * 1024},
                                          windows},
                                         0x1e,
                                         4 << 5,
                                         devices::galileo_model::gt64010,
                                         eeprom_3620,
                                         {}};
export inline constexpr definition c3640{{"c3640",
                                          r4700,
                                          128 * 1024 * 1024,
                                          {{0x1fc00000}, 2 * 1024 * 1024},
                                          windows},
                                         0x1e,
                                         0,
                                         devices::galileo_model::gt64010,
                                         eeprom_3640,
                                         bridges_3640};
export inline constexpr definition c3660{{"c3660",
                                          r5271,
                                          128 * 1024 * 1024,
                                          {{0x1fc00000}, 2 * 1024 * 1024},
                                          windows},
                                         0x34,
                                         3 << 5,
                                         devices::galileo_model::gt64120,
                                         eeprom_3660,
                                         bridges_3660};
} // namespace dynamips::c3600
