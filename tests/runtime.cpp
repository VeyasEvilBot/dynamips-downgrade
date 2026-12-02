#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <poll.h>
#include <print>
#include <string>
#include <string_view>
#include <thread>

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

fn setup_errors() -> bool {
  runtime::c7200_options options;
  options.image = "/nonexistent/ios.bin";
  let missing = runtime::machine::create(options);
  if (!check(!missing && missing.error().message.contains("/nonexistent"),
             "a missing image is a typed error naming the file"))
    return false;
  options = {};
  options.ram_megabytes = 4096;
  let large = runtime::machine::create(options);
  return check(!large && large.error().message.contains("RAM"),
               "RAM beyond the NPE-400 map is rejected at create");
}

// Without IOS the ROM hands off to an empty entry point; the worker reports
// the guest failure instead of hiding it, and a failed machine restarts.
fn rom_only() -> bool {
  let created = runtime::machine::create({});
  if (!check(created.has_value(), "create a ROM-only machine"))
    return false;
  let &machine = **created;
  if (!check(machine.state() == machine_state::stopped &&
                 !machine.pause() && !machine.resume(),
             "a created machine is stopped and cannot pause"))
    return false;
  if (!check(machine.start().has_value(), "start the ROM"))
    return false;
  if (!check(wait_for(machine, machine_state::failed, std::chrono::seconds{30}) &&
                 !machine.failure().empty(),
             "the guest failure surfaces as a failed state with a reason"))
    return false;
  return check(machine.start().has_value() &&
                   wait_for(machine, machine_state::failed,
                            std::chrono::seconds{30}) &&
                   machine.stop().has_value() &&
                   machine.state() == machine_state::failed,
               "a failed machine cold-restarts and stop keeps the result");
}

fn ios(const char *image) -> bool {
  char directory[] = "/tmp/dynamips-runtime-XXXXXX";
  if (!check(::mkdtemp(directory) != nullptr, "create socket directory"))
    return false;
  const std::string socket = std::string{directory} + "/console.sock";
  runtime::c7200_options options;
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
} // namespace

fn main() -> int {
  if (!setup_errors() || !rom_only())
    return 1;
  const char *image = std::getenv("DYNAMIPS_IOS_IMAGE");
  if (image && *image) {
    if (!ios(image))
      return 1;
    std::println("runtime: setup errors, failure reporting, restart and real "
                 "IOS console reattach, pause and stop passed");
  } else {
    std::println("runtime: setup errors, failure reporting and restart "
                 "passed; set DYNAMIPS_IOS_IMAGE for the IOS lifecycle");
  }
  return 0;
}
