module;

#include <chrono>
#include <condition_variable>
#include <cstdint>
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

#include <dynamips/macros.h>

export module runtime.machine;

import boot.application;
import host.console;
import machine.c7200_router;
import jit.devices;
import jit.dispatch;
import jit.execution;

export namespace dynamips::runtime {
enum class machine_state : std::uint8_t {
  stopped,
  running,
  paused,
  halted,
  failed
};

struct c7200_options {
  // Empty runs only the ROM, which stops when it finds no IOS entry point.
  std::string image;
  // Empty selects the built-in ROM.
  std::string rom;
  // Empty runs without a console endpoint; output is discarded.
  std::string console_socket;
  std::uint32_t ram_megabytes = 0;
  std::uint16_t configuration_register = 0;
};

enum class session_issue { invalid_state };

struct session_error {
  std::variant<session_issue, c7200::router_error, std::error_code> cause;
  std::string message;
};

// One embedded machine. A worker thread owns execution and console service
// while running; control calls only change requests and join the worker.
// Control calls may come from any thread but are serialized internally.
class machine {
public:
  machine(const machine &) = delete;
  fn operator=(const machine &) -> machine & = delete;

  ~machine() { shutdown(); }

  [[nodiscard]] static fn create(c7200_options options) noexcept
      -> std::expected<std::unique_ptr<machine>, session_error> {
    try {
      std::unique_ptr<machine> result{new machine{std::move(options)}};
      let router = result->build();
      if (!router)
        return std::unexpected(router.error());
      result->router_ = std::move(*router);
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
      if (used_) {
        router_.reset();
        let router = build();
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

private:
  c7200_options options_;
  std::unique_ptr<c7200::router> router_;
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

  explicit machine(c7200_options options) noexcept
      : options_(std::move(options)) {}

  static fn out_of_memory() noexcept -> session_error {
    return {std::make_error_code(std::errc::not_enough_memory), {}};
  }

  static fn invalid_state(const char *message) -> session_error {
    return {session_issue::invalid_state, message};
  }

  fn build() -> std::expected<std::unique_ptr<c7200::router>, session_error> {
    c7200::router_options router{
        .image = options_.image.empty() ? nullptr : options_.image.c_str(),
        .rom = options_.rom.empty() ? nullptr : options_.rom.c_str()};
    if (options_.ram_megabytes)
      router.ram_megabytes = options_.ram_megabytes;
    if (options_.configuration_register)
      router.configuration_register = options_.configuration_register;
    let created = c7200::router::create(router);
    if (!created)
      return std::unexpected(
          session_error{created.error(),
                        c7200::describe(created.error(), router.rom,
                                        router.image)});
    return std::move(*created);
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
      const let result = router_->run_slice(
          std::numeric_limits<std::uint64_t>::max(), boot::slice_blocks);
      if (console_) {
        const let serviced = boot::service_console(
            *console_, router_->services(), router_->io(), next_poll);
        if (!serviced) {
          finish(machine_state::failed,
                 std::format("console: {}", serviced.error().message()));
          return;
        }
      } else if (const let flushed = boot::flush_consoles(
                     router_->services(), router_->io(), nullptr, nullptr,
                     true);
                 !flushed) {
        finish(machine_state::failed,
               std::format("console: {}", flushed.error().message()));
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
    if (const let *guest = std::get_if<jit::dispatch_error>(&error.cause))
      return std::format("guest stopped at PC {:#x} (dispatcher error {})",
                         guest->pc, static_cast<unsigned>(guest->code));
    const let &device = std::get<jit::devices::service_error>(error.cause);
    return std::format("device {} service failed: {}", device.device.value,
                       device.cause.message());
  }
};
} // namespace dynamips::runtime
