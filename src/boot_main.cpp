#include <charconv>
#include <cstdint>
#include <exception>
#include <print>
#include <string_view>
#include <system_error>
#include <vector>

#include <dynamips/macros.h>

import boot.application;

namespace {
template <typename Number>
fn parse_number(std::string_view value, Number &number) noexcept -> bool {
  const let [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), number);
  return error == std::errc{} && end == value.data() + value.size();
}

fn invalid(std::string_view argument) -> int {
  std::println(stderr, "boot: invalid option or missing value: {}", argument);
  return 1;
}
} // namespace

fn main(int argc, char **argv) -> int {
  try {

    dynamips::boot::options config;
    std::vector<dynamips::boot::card_option> cards;
    std::vector<dynamips::boot::udp_option> links;
    for (int i = 1; i < argc; i++) {
      const std::string_view argument{argv[i]};
      if (argument == "--help") {
        std::println(
            "Usage: c7200-boot [--rom ELF] [--ios ELF_OR_ZIP] [--budget N] "
            "[--ram MB] [--card SLOT MODEL] [--udp SLOT LOCAL_PORT HOST "
            "REMOTE_PORT] "
            "[--stdio | --console PATH] [--dump-state] [--dump-ir] "
            "[--stop-at-handoff] [--platform c7200|c3600] "
            "[--chassis 3620|3640|3660]\n"
            "Boot a C7200 or C3600 ROM and IOS image.\n"
            "Default ROM: built in. No instruction limit unless "
            "--budget is set.\n"
            "--console listens on a raw Unix stream and waits for one client "
            "before running. Without it, console output goes to stdout.\n"
            "Exit 2 means boot is "
            "blocked or the instruction budget is exhausted.");
        return 0;
      }
      if (argument == "--stdio") {
        config.stdio_console = true;
        continue;
      }
      if (argument == "--stop-at-handoff") {
        config.stop_at_handoff = true;
        continue;
      }
      if (argument == "--dump-state") {
        config.dump_state = true;
        continue;
      }
      if (argument == "--dump-ir") {
        config.dump_ir = true;
        continue;
      }
      if (argument == "--card") {
        dynamips::boot::card_option card{};
        if (argc - i < 3 || !parse_number(argv[i + 1], card.slot))
          return invalid(argument);
        card.model = argv[i + 2];
        cards.push_back(card);
        i += 2;
        continue;
      }
      if (argument == "--udp") {
        dynamips::boot::udp_option link{};
        if (argc - i < 5 || !parse_number(argv[i + 1], link.slot) ||
            !parse_number(argv[i + 2], link.local_port) ||
            !parse_number(argv[i + 4], link.remote_port))
          return invalid(argument);
        link.remote_host = argv[i + 3];
        links.push_back(link);
        i += 4;
        continue;
      }
      if (i + 1 == argc)
        return invalid(argument);
      const std::string_view value{argv[i + 1]};
      if (argument == "--console") {
        if (config.console_path || value.empty())
          return invalid(argument);
        config.console_path = value;
      } else if (argument == "--rom") {
        config.rom = argv[i + 1];
      } else if (argument == "--ios") {
        config.ios = argv[i + 1];
      } else if (argument == "--platform") {
        config.platform = value;
      } else if (argument == "--chassis") {
        config.chassis = value;
      } else if (argument == "--ram") {
        if (!parse_number(value, config.ram_megabytes))
          return invalid(argument);
      } else if (argument == "--budget") {
        std::uint64_t budget = 0;
        if (!parse_number(value, budget))
          return invalid(argument);
        config.budget = budget;
      } else {
        return invalid(argument);
      }
      i++;
    }
    config.cards = cards;
    config.udp = links;
    return dynamips::boot::run(config);
  } catch (const std::exception &error) {
    std::println(stderr, "boot: {}", error.what());
    return 1;
  }
}
