#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <poll.h>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <variant>

#include <dynamips/macros.h>

import runtime.machine;

namespace {
namespace runtime = dynamips::runtime;
using runtime::machine_state;

const runtime::machine *observed = nullptr;

fn check(bool condition, std::string_view message) -> bool {
  if (!condition && observed)
    std::println(stderr, "runtime test: state {}, failure \"{}\"",
                 static_cast<int>(observed->state()), observed->failure());
  if (!condition)
    std::println(stderr, "runtime test: {}", message);
  return condition;
}

fn wait_for(const runtime::machine &machine, machine_state state,
              std::chrono::seconds limit) -> bool {
  const let deadline = std::chrono::steady_clock::now() + limit;
  while (machine.state() != state &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  return machine.state() == state;
}

// Reads console output until it contains text or the deadline passes.
fn read_until(int fd, std::string &output, std::string_view text,
                std::chrono::seconds limit) -> bool {
  const let deadline = std::chrono::steady_clock::now() + limit;
  while (output.find(text) == std::string::npos &&
         std::chrono::steady_clock::now() < deadline) {
    pollfd ready{fd, POLLIN, 0};
    if (::poll(&ready, 1, 100) <= 0)
      continue;
    char buffer[4096];
    const let count = ::read(fd, buffer, sizeof buffer);
    if (count <= 0)
      return false;
    output.append(buffer, static_cast<std::size_t>(count));
  }
  return output.find(text) != std::string::npos;
}

// Sanitizer builds boot IOS much more slowly; DYNAMIPS_IOS_SECONDS extends it.
fn ios_limit() -> std::chrono::seconds {
  const char *value = std::getenv("DYNAMIPS_IOS_SECONDS");
  const int seconds = value ? std::atoi(value) : 0;
  return std::chrono::seconds{seconds > 0 ? seconds : 180};
}

fn connect(const std::string &path) -> int {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&address),
                sizeof address) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// A loopback port that was free a moment ago.
fn free_port() -> std::uint16_t {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return 0;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof address;
  std::uint16_t port = 0;
  if (::bind(fd, reinterpret_cast<const sockaddr *>(&address), size) == 0 &&
      ::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &size) == 0)
    port = ntohs(address.sin_port);
  ::close(fd);
  return port;
}

fn connect_tcp(std::uint16_t port) -> int {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&address),
                sizeof address) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

fn type(int fd, std::string_view text) -> bool {
  return ::write(fd, text.data(), text.size()) ==
         static_cast<::ssize_t>(text.size());
}

fn setup_errors() -> bool {
  runtime::machine_options options;
  options.image = "/nonexistent/ios.bin";
  let missing = runtime::machine::create(options);
  if (!check(!missing && missing.error().message.contains("/nonexistent"),
             "a missing image is a typed error naming the file"))
    return false;
  options = {};
  options.ram_megabytes = 4096;
  let large = runtime::machine::create(options);
  if (!check(!large && large.error().message.contains("RAM"),
             "RAM beyond the NPE-400 map is rejected at create"))
    return false;
  const let unsupported = [](const runtime::machine_options &requested) {
    let result = runtime::machine::create(requested);
    return !result &&
           std::holds_alternative<runtime::session_issue>(
               result.error().cause) &&
           std::get<runtime::session_issue>(result.error().cause) ==
               runtime::session_issue::unsupported;
  };
  options = {};
  options.platform = runtime::platform::c1700;
  runtime::machine_options model;
  model.cards.push_back({1, "PA-4T+"});
  runtime::machine_options slot;
  slot.cards.push_back({7, "PA-FE-TX"});
  runtime::machine_options port;
  port.cards.push_back({1, "PA-FE-TX"});
  port.links.push_back({1, 1, 0, "127.0.0.1", 9});
  runtime::machine_options module;
  module.platform = runtime::platform::c3600;
  module.cards.push_back({1, "NM-1FE-TX"});
  runtime::machine_options consoles;
  consoles.console_socket = "/tmp/unused.sock";
  consoles.console_port = 1;
  if (!check(unsupported(options) && unsupported(model) && unsupported(slot) &&
                 unsupported(port) && unsupported(module) &&
                 unsupported(consoles),
             "unmodeled platforms, cards, slots, ports and conflicting "
             "consoles are typed unsupported errors"))
    return false;
  runtime::machine_options empty;
  empty.links.push_back({1, 0, 0, "127.0.0.1", 9});
  let unfitted = runtime::machine::create(empty);
  return check(!unfitted && unfitted.error().message.contains("slot"),
               "a link to an empty slot is a setup error");
}

// C7200 cards and UDP links are fitted at create; a restart releases the
// bound local port before the new router binds it again.
fn cards_and_links() -> bool {
  runtime::machine_options options;
  options.cards.push_back({0, "C7200-IO-FE"});
  options.cards.push_back({1, "PA-FE-TX"});
  const std::uint16_t local = free_port();
  options.links.push_back({1, 0, local, "127.0.0.1", free_port()});
  let created = runtime::machine::create(options);
  if (!check(created.has_value(), "create a C7200 with cards and a UDP link"))
    return false;
  let &machine = **created;
  return check(
      machine.start().has_value() &&
          wait_for(machine, machine_state::failed, std::chrono::seconds{30}) &&
          machine.start().has_value() &&
          wait_for(machine, machine_state::failed, std::chrono::seconds{30}),
      "a machine with a bound UDP link cold-restarts");
}

// Configurations reach the IOS NVRAM layout in the state directory, survive
// a new machine, and stay when a later machine provisions nothing.
fn persistence() -> bool {
  char directory[] = "/tmp/dynamips-state-XXXXXX";
  if (!check(::mkdtemp(directory) != nullptr, "create state directory"))
    return false;
  bool passed = true;
  {
    runtime::machine_options options;
    options.state_directory = directory;
    options.startup_config = "hostname R7\nend\n";
    options.private_config = "";
    let created = runtime::machine::create(options);
    std::string startup, private_config;
    passed =
        check(created.has_value(), "create with a state directory") &&
        check(
            (*created)->read_config(startup, private_config).value_or(false) &&
                startup == "hostname R7\nend\n" && private_config.empty(),
            "startup-config is stored in NVRAM");
  }
  {
    runtime::machine_options options;
    options.state_directory = directory;
    let reopened = runtime::machine::create(options);
    std::string startup, private_config;
    passed = passed && check(reopened.has_value() &&
                                 (*reopened)
                                     ->read_config(startup, private_config)
                                     .value_or(false) &&
                                 startup == "hostname R7\nend\n",
                             "reopening keeps the stored configuration");
  }
  passed =
      passed &&
      check(std::filesystem::file_size(std::string{directory} + "/nvram") ==
                    128 * 1024 &&
                std::filesystem::file_size(std::string{directory} +
                                           "/bootflash") == 8 * 1024 * 1024,
            "native nvram and bootflash files have device sizes");
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  return passed;
}

// Without IOS the ROM hands off to an empty entry point; the worker reports
// the guest failure instead of hiding it, and a failed machine restarts.
fn rom_only() -> bool {
  let created = runtime::machine::create({});
  if (!check(created.has_value(), "create a ROM-only machine"))
    return false;
  let &machine = **created;
  if (!check(machine.state() == machine_state::stopped && !machine.pause() &&
                 !machine.resume(),
             "a created machine is stopped and cannot pause"))
    return false;
  if (!check(machine.start().has_value(), "start the ROM"))
    return false;
  if (!check(
          wait_for(machine, machine_state::failed, std::chrono::seconds{30}) &&
              !machine.failure().empty(),
          "the guest failure surfaces as a failed state with a reason"))
    return false;
  return check(
      machine.start().has_value() &&
          wait_for(machine, machine_state::failed, std::chrono::seconds{30}) &&
          machine.stop().has_value() &&
          machine.state() == machine_state::failed,
      "a failed machine cold-restarts and stop keeps the result");
}

fn ios(const char *image) -> bool {
  char directory[] = "/tmp/dynamips-runtime-XXXXXX";
  if (!check(::mkdtemp(directory) != nullptr, "create socket directory"))
    return false;
  const std::string socket = std::string{directory} + "/console.sock";
  runtime::machine_options options;
  options.image = image;
  options.console_socket = socket;
  let created = runtime::machine::create(options);
  if (!check(created.has_value(), "create an IOS machine with a console"))
    return false;
  let &machine = **created;
  observed = &machine;
  if (!check(machine.start().has_value(), "start IOS without a client"))
    return false;
  // Output before the first client is discarded; boot does not wait for it.
  std::this_thread::sleep_for(std::chrono::seconds{2});
  bool passed = check(machine.state() == machine_state::running,
                      "IOS keeps running with no console client") &&
                check(!machine.start(), "a running machine rejects start");
  for (int round = 0; passed && round < 2; round++) {
    const int fd = connect(socket);
    std::string output;
    passed = check(fd >= 0, "attach a console client") &&
             check(::write(fd, "\r", 1) == 1, "send RETURN") &&
             check(read_until(fd, output, "Router", ios_limit()),
                   "IOS answers on the attached console");
    if (fd >= 0)
      ::close(fd);
  }
  passed = passed && check(machine.pause().has_value() &&
                               machine.state() == machine_state::paused &&
                               machine.resume().has_value() &&
                               machine.state() == machine_state::running,
                           "pause and resume a running guest");
  passed = passed && check(machine.stop().has_value() &&
                               machine.state() == machine_state::stopped,
                           "stop joins the worker");
  passed = passed && check(machine.start().has_value() &&
                               machine.state() == machine_state::running &&
                               machine.stop().has_value(),
                           "a stopped machine cold-restarts");
  observed = nullptr;
  created->reset();
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  return passed && check(!std::filesystem::exists(socket),
                         "destroying the machine removes its socket");
}

// A provisioned startup-config names the router, IOS saves a change over the
// Telnet console, and the saved NVRAM survives a cold restart.
fn ios_config(const char *image,
              runtime::platform platform = runtime::platform::c7200,
              const char *chassis = "") -> bool {
  char directory[] = "/tmp/dynamips-ios-state-XXXXXX";
  if (!check(::mkdtemp(directory) != nullptr, "create state directory"))
    return false;
  runtime::machine_options options;
  options.image = image;
  options.platform = platform;
  options.chassis = chassis;
  options.state_directory = directory;
  options.console_port = free_port();
  options.startup_config = "hostname R7\nend\n";
  let created = runtime::machine::create(options);
  if (!check(created.has_value(), "create IOS with a Telnet console"))
    return false;
  let &machine = **created;
  observed = &machine;
  std::string output;
  int fd = -1;
  bool passed = check(machine.start().has_value(), "start IOS");
  for (int attempt = 0; passed && fd < 0 && attempt < 50; attempt++) {
    fd = connect_tcp(options.console_port);
    if (fd < 0)
      std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  passed = passed && check(fd >= 0, "attach to the Telnet console");
  // RETURN until the provisioned hostname answers.
  const let prompt = [&](std::string_view expected) {
    const let deadline = std::chrono::steady_clock::now() + ios_limit();
    while (std::chrono::steady_clock::now() < deadline) {
      if (!type(fd, "\r"))
        return false;
      if (read_until(fd, output, expected, std::chrono::seconds{3}))
        return true;
    }
    return false;
  };
  passed = passed && check(prompt("R7>"), "IOS applies the startup-config");
  if (!passed)
    std::println(stderr, "runtime test: console tail:\n{}",
                 output.substr(output.size() > 600 ? output.size() - 600 : 0));
  output.clear();
  passed =
      passed && check(type(fd, "enable\rconfigure terminal\rhostname R8\rend\r"
                               "write memory\r") &&
                          read_until(fd, output, "[OK]", ios_limit()),
                      "IOS saves a changed configuration to NVRAM");
  if (fd >= 0)
    ::close(fd);
  std::string startup, private_config;
  passed =
      passed &&
      check(machine.stop().has_value() &&
                machine.read_config(startup, private_config).value_or(false) &&
                startup.contains("hostname R8"),
            "the saved configuration is readable after stop");
  passed = passed && check(machine.start().has_value(), "restart IOS");
  fd = -1;
  for (int attempt = 0; passed && fd < 0 && attempt < 50; attempt++) {
    fd = connect_tcp(options.console_port);
    if (fd < 0)
      std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  output.clear();
  passed = passed && check(fd >= 0 && prompt("R8>"),
                           "the saved hostname survives a cold restart");
  if (fd >= 0)
    ::close(fd);
  observed = nullptr;
  created->reset();
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  return passed;
}
} // namespace

fn main() -> int {
  if (!setup_errors() || !persistence() || !rom_only() || !cards_and_links())
    return 1;
  const char *image = std::getenv("DYNAMIPS_IOS_IMAGE");
  // DYNAMIPS_C3600_IMAGE boots a C3640 image through the same checks.
  if (const char *c3600 = std::getenv("DYNAMIPS_C3600_IMAGE");
      c3600 && *c3600) {
    if (!ios_config(c3600, runtime::platform::c3600, "3640"))
      return 1;
    std::println("runtime: C3640 Telnet and saved configuration passed");
  }
  if (image && *image) {
    if (!ios(image) || !ios_config(image))
      return 1;
    std::println("runtime: setup errors, persistence, failure reporting, "
                 "restart, real IOS console reattach, pause, stop, Telnet "
                 "and saved configuration passed");
  } else {
    std::println("runtime: setup errors, persistence, failure reporting and "
                 "restart passed; set DYNAMIPS_IOS_IMAGE for the IOS "
                 "lifecycle");
  }
  return 0;
}
