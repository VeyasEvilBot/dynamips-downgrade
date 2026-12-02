#include <algorithm>
#include <cstddef>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <dynamips/dynamips.h>
#include <dynamips/macros.h>

import runtime.machine;

namespace runtime = dynamips::runtime;

// C entry points never throw: every call below is noexcept or guarded.
struct dyn_machine {
  std::unique_ptr<runtime::machine> value;
};

namespace {
fn copy(std::string_view text, char *buffer, std::size_t size) noexcept
    -> std::size_t {
  if (buffer && size) {
    const let count = std::min(text.size(), size - 1);
    std::memcpy(buffer, text.data(), count);
    buffer[count] = '\0';
  }
  return text.size();
}

fn status(const runtime::session_error &error, char *buffer,
          std::size_t size) noexcept -> dyn_status {
  copy(error.message, buffer, size);
  if (std::holds_alternative<runtime::session_issue>(error.cause))
    return DYN_ERR_INVALID_STATE;
  if (const let *host = std::get_if<std::error_code>(&error.cause))
    return *host == std::errc::not_enough_memory ? DYN_ERR_NO_MEMORY
                                                 : DYN_ERR_SYSTEM;
  return DYN_ERR_SETUP;
}

fn text(const char *value) -> std::string { return value ? value : ""; }
} // namespace

cfn dyn_c7200_create(const dyn_c7200_config *config, dyn_machine **machine,
                     char *error, std::size_t error_size)
    -> dyn_status {
  if (!machine)
    return DYN_ERR_INVALID_ARGUMENT;
  *machine = nullptr;
  if (!config) {
    copy("config is required", error, error_size);
    return DYN_ERR_INVALID_ARGUMENT;
  }
  try {
    let created = runtime::machine::create(
        {text(config->image), text(config->rom), text(config->console_socket),
         config->ram_megabytes, config->configuration_register});
    if (!created)
      return status(created.error(), error, error_size);
    *machine = new dyn_machine{std::move(*created)};
    copy({}, error, error_size);
    return DYN_OK;
  } catch (const std::bad_alloc &) {
    copy("out of memory", error, error_size);
    return DYN_ERR_NO_MEMORY;
  } catch (const std::exception &failure) {
    copy(failure.what(), error, error_size);
    return DYN_ERR_SYSTEM;
  }
}

cfn dyn_machine_start(dyn_machine *machine, char *error,
                      std::size_t error_size) -> dyn_status {
  if (!machine)
    return DYN_ERR_INVALID_ARGUMENT;
  const let started = machine->value->start();
  if (!started)
    return status(started.error(), error, error_size);
  copy({}, error, error_size);
  return DYN_OK;
}

cfn dyn_machine_pause(dyn_machine *machine) -> dyn_status {
  if (!machine)
    return DYN_ERR_INVALID_ARGUMENT;
  return machine->value->pause() ? DYN_OK : DYN_ERR_INVALID_STATE;
}

cfn dyn_machine_resume(dyn_machine *machine) -> dyn_status {
  if (!machine)
    return DYN_ERR_INVALID_ARGUMENT;
  return machine->value->resume() ? DYN_OK : DYN_ERR_INVALID_STATE;
}

cfn dyn_machine_stop(dyn_machine *machine) -> dyn_status {
  if (!machine)
    return DYN_ERR_INVALID_ARGUMENT;
  return machine->value->stop() ? DYN_OK : DYN_ERR_INVALID_STATE;
}

cfn dyn_machine_state(const dyn_machine *machine) -> dyn_state {
  if (!machine)
    return DYN_STOPPED;
  switch (machine->value->state()) {
  case runtime::machine_state::stopped:
    return DYN_STOPPED;
  case runtime::machine_state::running:
    return DYN_RUNNING;
  case runtime::machine_state::paused:
    return DYN_PAUSED;
  case runtime::machine_state::halted:
    return DYN_HALTED;
  case runtime::machine_state::failed:
    return DYN_FAILED;
  }
  return DYN_FAILED;
}

cfn dyn_machine_failure(const dyn_machine *machine, char *buffer,
                        std::size_t size) -> std::size_t {
  if (!machine)
    return copy({}, buffer, size);
  try {
    return copy(machine->value->failure(), buffer, size);
  } catch (const std::bad_alloc &) {
    return copy("out of memory", buffer, size);
  }
}

cfn dyn_machine_destroy(dyn_machine *machine) -> void {
  delete machine;
}
