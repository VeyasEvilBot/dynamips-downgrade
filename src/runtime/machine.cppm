module;

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <exception>
#include <expected>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <dynamips/macros.h>

export module runtime.machine;

import boot.application;
import host.console;
import machine.c3600_router;
import machine.c7200_router;
import jit.devices;
import jit.dispatch;
import jit.execution;
import jit.memory;

export namespace dynamips::runtime {
enum class machine_state : std::uint8_t {
  stopped,
  running,
  paused,
  halted,
  failed
};

enum class platform : std::uint8_t {
  c7200,
  c3600,
  c2691,
  c3725,
  c3745,
  c2600,
  c1700
};

struct card {
  std::uint32_t slot = 0;
  std::string model;
};

// Ethernet frames carried one per UDP datagram, as legacy UDP NIOs do.
struct udp_link {
  std::uint32_t slot = 0;
  std::uint32_t port = 0;
  std::uint16_t local_port = 0;
  std::string remote_host;
  std::uint16_t remote_port = 0;
};

struct machine_options {
  runtime::platform platform = runtime::platform::c7200;
  // Platform-specific chassis, NPE or mainboard model; empty selects the
  // default.
  std::string chassis;
  std::string midplane;
  // Empty runs only the ROM, which stops when it finds no IOS entry point.
  std::string image;
  // Empty selects the built-in ROM.
  std::string rom;
  std::uint32_t ram_megabytes = 0;
  std::uint16_t configuration_register = 0;
  std::optional<std::array<std::uint8_t, 6>> mac_address{};
  // Holds nvram and bootflash files; empty keeps state in memory.
  std::string state_directory;
  // Unix socket console; empty runs without one.
  std::string console_socket;
  // Telnet console on console_address:console_port when the port is set.
  std::uint16_t console_port = 0;
  std::string console_address;
  // Absent keeps the configuration stored in NVRAM.
  std::optional<std::string> startup_config{};
  std::optional<std::string> private_config{};
  std::vector<card> cards;
  std::vector<udp_link> links;
};

enum class session_issue { invalid_state, unsupported };

struct session_error {
  std::variant<session_issue, c7200::router_error, c3600::router_error,
               std::error_code>
      cause;
  std::string message;
};

// One embedded machine. A worker thread owns execution and console service
// while running; control calls only change requests and join the worker.
// Control calls may come from any thread but are serialized internally.
class machine {
  using router_handle = std::variant<std::unique_ptr<c7200::router>,
                                     std::unique_ptr<c3600::router>>;

  router_handle router_;

  fn has_router() const noexcept -> bool {
    return std::visit([](const let &router) { return router != nullptr; },
                      router_);
  }

  template <typename Visitor> fn with_router(Visitor &&visitor) {
    return std::visit([&](let &router) { return visitor(*router); }, router_);
  }

public:
  machine(const machine &) = delete;
  fn operator=(const machine &) -> machine & = delete;

  ~machine() { shutdown(); }

  [[nodiscard]] static fn create(machine_options options) noexcept
      -> std::expected<std::unique_ptr<machine>, session_error> {
    try {
      if (let unsupported = check(options))
        return std::unexpected(std::move(*unsupported));
      std::unique_ptr<machine> result{new machine{std::move(options)}};
      let router = result->build(true);
      if (!router)
        return std::unexpected(router.error());
      result->router_ = std::move(*router);
      if (!result->options_.console_socket.empty() &&
          result->options_.console_port != 0)
        return std::unexpected(
            session_error{session_issue::unsupported,
                          "choose either a Unix socket or a TCP console"});
      if (result->options_.console_port != 0) {
        let console = host::console_transport::listen_tcp(
            result->options_.console_address, result->options_.console_port);
        if (!console)
          return std::unexpected(session_error{
              console.error(),
              std::format("console port {}: {}", result->options_.console_port,
                          console.error().message())});
        result->console_ = std::move(*console);
      }
      if (!result->options_.console_socket.empty()) {
        let console = host::console_transport::listen(
            result->options_.console_socket, false, true);
        if (!console)
          return std::unexpected(session_error{
              console.error(),
              std::format("console {}: {}", result->options_.console_socket,
                          console.error().message())});
        result->console_ = std::move(*console);
      }
      return result;
    } catch (const std::bad_alloc &) {
      return std::unexpected(out_of_memory());
    }
  }

  [[nodiscard]] fn start() noexcept -> std::expected<void, session_error> {
    std::lock_guard control{control_};
    const let current = state();
    if (current == machine_state::running || current == machine_state::paused)
      return std::unexpected(invalid_state("already started"));
    // A halted or failed worker has returned; only its thread remains.
    join();
    try {
      // A finished guest restarts from a cold boot with fresh firmware state.
      if (used_ || !has_router()) {
        if (has_router())
          if (const let flushed =
                  with_router([](let &router) { return router.flush(); }))
            return std::unexpected(session_error{
                flushed, std::format("state files: {}", flushed.message())});
        // UDP links rebind their local ports, so the old router goes first.
        // Without links it stays usable for read_config if the build fails.
        if (!options_.links.empty())
          router_ = {};
        let router = build(false);
        if (!router)
          return std::unexpected(router.error());
        router_ = std::move(*router);
      }
      {
        std::lock_guard lock{mutex_};
        stop_requested_ = false;
        pause_requested_ = false;
        failure_.clear();
        state_ = machine_state::running;
      }
      used_ = true;
      worker_ = std::thread{[this] noexcept { work(); }};
      return {};
    } catch (const std::bad_alloc &) {
      set_state(machine_state::stopped);
      return std::unexpected(out_of_memory());
    } catch (const std::system_error &error) {
      set_state(machine_state::stopped);
      return std::unexpected(session_error{error.code(), error.what()});
    }
  }

  [[nodiscard]] fn pause() noexcept -> std::expected<void, session_error> {
    std::lock_guard control{control_};
    std::lock_guard lock{mutex_};
    if (state_ != machine_state::running)
      return std::unexpected(invalid_state("not running"));
    pause_requested_ = true;
    state_ = machine_state::paused;
    return {};
  }

  [[nodiscard]] fn resume() noexcept -> std::expected<void, session_error> {
    std::lock_guard control{control_};
    {
      std::lock_guard lock{mutex_};
      if (state_ != machine_state::paused)
        return std::unexpected(invalid_state("not paused"));
      pause_requested_ = false;
      state_ = machine_state::running;
    }
    wake_.notify_one();
    return {};
  }

  // Stopping a machine that already finished keeps its halted or failed state.
  [[nodiscard]] fn stop() noexcept -> std::expected<void, session_error> {
    shutdown();
    return {};
  }

  fn state() const noexcept -> machine_state {
    std::lock_guard lock{mutex_};
    return state_;
  }

  // The reason for the last failed state, empty otherwise.
  fn failure() const -> std::string {
    std::lock_guard lock{mutex_};
    return failure_;
  }

  // Reads the startup and private configurations from NVRAM. The machine
  // must not be running, so the guest is not writing NVRAM concurrently.
  [[nodiscard]] fn read_config(std::string &startup,
                                std::string &private_config)
      -> std::expected<bool, session_error> {
    std::lock_guard control{control_};
    const let current = state();
    if (current == machine_state::running || current == machine_state::paused)
      return std::unexpected(invalid_state("stop the machine first"));
    if (!has_router())
      return std::unexpected(invalid_state("the last start failed"));
    try {
      return with_router(
          [&](let &router) -> std::expected<bool, session_error> {
            let found = router.read_config(startup, private_config);
            if (!found)
              return std::unexpected(session_error{
                  found.error(), "NVRAM holds an unreadable configuration"});
            return *found;
          });
    } catch (const std::bad_alloc &) {
      return std::unexpected(out_of_memory());
    }
  }

private:
  machine_options options_;
  std::unique_ptr<host::console_transport> console_;
  std::thread worker_;
  std::mutex control_;
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  machine_state state_ = machine_state::stopped;
  bool stop_requested_ = false;
  bool pause_requested_ = false;
  bool used_ = false;
  std::string failure_;

  explicit machine(machine_options options) noexcept
      : options_(std::move(options)) {}

  static fn unsupported(std::string message) -> session_error {
    return {session_issue::unsupported, std::move(message)};
  }

  // Rejects hardware the new core does not model yet.
  static fn check(const machine_options &options)
      -> std::optional<session_error> {
    switch (options.platform) {
    case platform::c7200:
      if (!options.chassis.empty() && options.chassis != "npe-400")
        return unsupported("only the NPE-400 is implemented");
      if (!options.midplane.empty() && options.midplane != "vxr")
        return unsupported("only the VXR midplane is implemented");
      for (const let &link : options.links)
        if (link.port != 0)
          return unsupported("C7200 FastEthernet adapters have only port 0");
      break;
    case platform::c3600:
      if (!c3600_chassis(options.chassis))
        return unsupported("C3600 chassis must be 3620, 3640 or 3660");
      if (!options.midplane.empty())
        return unsupported("only the C7200 has a midplane");
      if (!options.cards.empty() || !options.links.empty())
        return unsupported("C3600 network modules are not implemented yet");
      break;
    default:
      return unsupported("platform is not implemented on the native core yet");
    }
    if (options.mac_address)
      return unsupported("chassis MAC address programming is not "
                         "implemented yet");
    return std::nullopt;
  }

  static fn c3600_chassis(const std::string &name) noexcept
      -> std::optional<c3600::chassis> {
    if (name.empty() || name == "3640")
      return c3600::chassis::c3640;
    if (name == "3620")
      return c3600::chassis::c3620;
    if (name == "3660")
      return c3600::chassis::c3660;
    return std::nullopt;
  }

  static fn out_of_memory() noexcept -> session_error {
    return {std::make_error_code(std::errc::not_enough_memory), {}};
  }

  static fn invalid_state(const char *message) -> session_error {
    return {session_issue::invalid_state, message};
  }

  // Configurations are provisioned once; a restart keeps what IOS saved.
  fn build(bool provision) -> std::expected<router_handle, session_error> {
    std::string nvram, bootflash;
    if (!options_.state_directory.empty()) {
      const std::filesystem::path directory{options_.state_directory};
      nvram = (directory / "nvram").string();
      bootflash = (directory / "bootflash").string();
    }
    const let fill = [&](let &router) {
      router.image = options_.image.empty() ? nullptr : options_.image.c_str();
      router.rom = options_.rom.empty() ? nullptr : options_.rom.c_str();
      if (options_.ram_megabytes)
        router.ram_megabytes = options_.ram_megabytes;
      if (options_.configuration_register)
        router.configuration_register = options_.configuration_register;
      if (!nvram.empty()) {
        router.nvram_path = nvram.c_str();
        router.bootflash_path = bootflash.c_str();
      }
      if (provision && options_.startup_config)
        router.startup_config =
            std::as_bytes(std::span{*options_.startup_config});
      if (provision && options_.private_config)
        router.private_config =
            std::as_bytes(std::span{*options_.private_config});
    };
    if (options_.platform == platform::c3600) {
      c3600::router_options router{
          .model =
              c3600_chassis(options_.chassis).value_or(c3600::chassis::c3640)};
      fill(router);
      let created = c3600::router::create(router);
      if (!created)
        return std::unexpected(session_error{
            created.error(),
            c3600::describe(created.error(), router.rom, router.image)});
      return router_handle{std::move(*created)};
    }
    c7200::router_options router;
    fill(router);
    let created = c7200::router::create(router);
    if (!created)
      return std::unexpected(session_error{
          created.error(),
          c7200::describe(created.error(), router.rom, router.image)});
    // Unmodeled cards and slots are unsupported rather than setup failures.
    const let configuration = [&](const c7200::router_error &error) {
      const let *issue = std::get_if<c7200::router_issue>(&error.cause);
      std::string message =
          c7200::describe(error, router.rom, router.image);
      if (issue && (*issue == c7200::router_issue::unsupported_card ||
                    *issue == c7200::router_issue::invalid_slot ||
                    *issue == c7200::router_issue::invalid_port))
        return session_error{session_issue::unsupported, std::move(message)};
      return session_error{error, std::move(message)};
    };
    for (const let &card : options_.cards)
      if (const let fitted = (*created)->add_card(card.slot, card.model);
          !fitted)
        return std::unexpected(configuration(fitted.error()));
    for (const let &link : options_.links)
      if (const let attached = (*created)->attach_udp(
              link.slot, link.port, link.local_port, link.remote_host,
              link.remote_port);
          !attached)
        return std::unexpected(configuration(attached.error()));
    return router_handle{std::move(*created)};
  }

  fn shutdown() noexcept -> void {
    std::lock_guard control{control_};
    {
      std::lock_guard lock{mutex_};
      stop_requested_ = true;
    }
    wake_.notify_one();
    join();
    std::lock_guard lock{mutex_};
    if (state_ == machine_state::running || state_ == machine_state::paused)
      state_ = machine_state::stopped;
    // A failed create leaves no router behind.
    const let flushed = std::visit(
        [](const let &router) {
          return router ? router->flush() : std::error_code{};
        },
        router_);
    if (flushed && failure_.empty())
      failure_ = std::format("state files: {}", flushed.message());
  }

  fn set_state(machine_state state) noexcept -> void {
    std::lock_guard lock{mutex_};
    state_ = state;
  }

  fn join() noexcept -> void {
    if (worker_.joinable())
      worker_.join();
  }

  fn finish(machine_state state, std::string reason) noexcept -> void {
    std::lock_guard lock{mutex_};
    failure_ = std::move(reason);
    state_ = state;
  }

  fn work() noexcept -> void {
    try {
      run();
    } catch (const std::exception &error) {
      finish(machine_state::failed, error.what());
    }
  }

  fn run() -> void {
    std::chrono::steady_clock::time_point next_poll{};
    for (;;) {
      {
        std::unique_lock lock{mutex_};
        wake_.wait(lock,
                   [this] { return stop_requested_ || !pause_requested_; });
        if (stop_requested_)
          return;
      }
      const let result = with_router([](let &router) {
        return router.run_slice(std::numeric_limits<std::uint64_t>::max(),
                                boot::slice_blocks);
      });
      const let console = with_router(
          [&](let &router) -> std::expected<void, std::error_code> {
            if (console_) {
              const let serviced = boot::service_console(
                  *console_, router.services(), router.io(), next_poll);
              if (!serviced)
                return std::unexpected(serviced.error());
              return {};
            }
            return boot::flush_consoles(router.services(), router.io(), nullptr,
                                        nullptr, true);
          });
      if (!console) {
        finish(machine_state::failed,
               std::format("console: {}", console.error().message()));
        return;
      }
      if (!result) {
        finish(machine_state::failed, describe(result.error()));
        return;
      }
      if (result->reason == jit::stop_reason::handoff ||
          result->reason == jit::stop_reason::completed) {
        finish(machine_state::halted, {});
        return;
      }
    }
  }

  static fn describe(const jit::execution_error &error) -> std::string {
    if (const let *guest = std::get_if<jit::dispatch_error>(&error.cause)) {
      if (guest->code == jit::dispatch_error_code::memory)
        return std::format(
            "guest stopped at PC {:#x}: memory fault {} at {:#x} ({} {} "
            "bytes)",
            guest->pc, static_cast<unsigned>(guest->access.reason),
            guest->access.address.value,
            guest->access.access == jit::memory::access_kind::write ? "write"
                                                                    : "read",
            static_cast<unsigned>(guest->access.size));
      return std::format("guest stopped at PC {:#x} (dispatcher error {})",
                         guest->pc, static_cast<unsigned>(guest->code));
    }
    const let &device = std::get<jit::devices::service_error>(error.cause);
    return std::format("device {} service failed: {}", device.device.value,
                       device.cause.message());
  }
};
} // namespace dynamips::runtime
