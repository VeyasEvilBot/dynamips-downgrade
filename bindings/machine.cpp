#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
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
    // An empty view may have a null data pointer, which memcpy forbids.
    if (count)
      std::memcpy(buffer, text.data(), count);
    buffer[count] = '\0';
  }
  return text.size();
}

fn status(const runtime::session_error &error, char *buffer,
            std::size_t size) noexcept -> dyn_status {
  copy(error.message, buffer, size);
  if (const let *issue = std::get_if<runtime::session_issue>(&error.cause))
    return *issue == runtime::session_issue::unsupported
               ? DYN_ERR_UNSUPPORTED
               : DYN_ERR_INVALID_STATE;
  if (const let *host = std::get_if<std::error_code>(&error.cause))
    return *host == std::errc::not_enough_memory ? DYN_ERR_NO_MEMORY
                                                 : DYN_ERR_SYSTEM;
  return DYN_ERR_SETUP;
}

fn text(const char *value) -> std::string { return value ? value : ""; }

fn bytes(dyn_bytes value) -> std::optional<std::string> {
  if (!value.data)
    return std::nullopt;
  return std::string{value.data, value.size};
}

// Validates borrowed C arrays and copies them into owned options.
fn options(const dyn_machine_config &config, char *error,
             std::size_t error_size)
    -> std::optional<runtime::machine_options> {
  if (static_cast<unsigned>(config.platform) > DYN_C1700 ||
      (config.card_count && !config.cards) ||
      (config.link_count && !config.links) ||
      (config.startup_config.size && !config.startup_config.data) ||
      (config.private_config.size && !config.private_config.data)) {
    copy("invalid platform, card, link or configuration buffer", error,
         error_size);
    return std::nullopt;
  }
  runtime::machine_options result{
      .platform = static_cast<runtime::platform>(config.platform),
      .chassis = text(config.chassis),
      .midplane = text(config.midplane),
      .image = text(config.image),
      .rom = text(config.rom),
      .ram_megabytes = config.ram_megabytes,
      .configuration_register = config.configuration_register,
      .state_directory = text(config.state_directory),
      .console_socket = text(config.console_socket),
      .console_port = config.console_port,
      .console_address = text(config.console_address),
      .startup_config = bytes(config.startup_config),
      .private_config = bytes(config.private_config),
      .cards = {},
      .links = {}};
  if (config.mac_address) {
    std::array<std::uint8_t, 6> mac{};
    std::copy_n(config.mac_address, mac.size(), mac.begin());
    result.mac_address = mac;
  }
  for (const let &card : std::span{config.cards, config.card_count}) {
    if (!card.model) {
      copy("card model is required", error, error_size);
      return std::nullopt;
    }
    result.cards.push_back({card.slot, card.model});
  }
  for (const let &link : std::span{config.links, config.link_count}) {
    if (!link.remote_host || !link.local_port || !link.remote_port) {
      copy("UDP links need local and remote endpoints", error, error_size);
      return std::nullopt;
    }
    result.links.push_back({link.slot, link.port, link.local_port,
                            link.remote_host, link.remote_port});
  }
  return result;
}

fn duplicate(const std::string &value) noexcept -> dyn_bytes {
  let *data =
      static_cast<char *>(std::malloc(value.size() ? value.size() : 1));
  if (data)
    std::memcpy(data, value.data(), value.size());
  return {data, data ? value.size() : 0};
}
} // namespace

cfn dyn_machine_create(const dyn_machine_config *config, dyn_machine **machine,
                       char *error, std::size_t error_size) -> dyn_status {
  if (!machine)
    return DYN_ERR_INVALID_ARGUMENT;
  *machine = nullptr;
  if (!config) {
    copy("config is required", error, error_size);
    return DYN_ERR_INVALID_ARGUMENT;
  }
  try {
    let requested = options(*config, error, error_size);
    if (!requested)
      return DYN_ERR_INVALID_ARGUMENT;
    let created = runtime::machine::create(std::move(*requested));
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

cfn dyn_machine_start(dyn_machine *machine, char *error, std::size_t error_size)
    -> dyn_status {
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

cfn dyn_machine_read_config(dyn_machine *machine, dyn_bytes *startup_config,
                            dyn_bytes *private_config, char *error,
                            std::size_t error_size) -> dyn_status {
  if (!machine || !startup_config || !private_config)
    return DYN_ERR_INVALID_ARGUMENT;
  *startup_config = {};
  *private_config = {};
  try {
    std::string startup, private_text;
    let found = machine->value->read_config(startup, private_text);
    if (!found)
      return status(found.error(), error, error_size);
    copy({}, error, error_size);
    if (!*found)
      return DYN_OK;
    *startup_config = duplicate(startup);
    *private_config = duplicate(private_text);
    if (!startup_config->data || !private_config->data) {
      std::free(const_cast<char *>(startup_config->data));
      std::free(const_cast<char *>(private_config->data));
      *startup_config = {};
      *private_config = {};
      copy("out of memory", error, error_size);
      return DYN_ERR_NO_MEMORY;
    }
    return DYN_OK;
  } catch (const std::bad_alloc &) {
    copy("out of memory", error, error_size);
    return DYN_ERR_NO_MEMORY;
  }
}

cfn dyn_free(const void *data) -> void { std::free(const_cast<void *>(data)); }

cfn dyn_machine_destroy(dyn_machine *machine) -> void { delete machine; }
