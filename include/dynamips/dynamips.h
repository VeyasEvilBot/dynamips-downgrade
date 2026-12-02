#ifndef DYNAMIPS_DYNAMIPS_H
#define DYNAMIPS_DYNAMIPS_H

/*
 * Embedding API for the native emulator core.
 *
 * A machine handle owns one emulated router. Calls on one handle may come
 * from any thread and are serialized internally; the emulator runs on its
 * own worker thread and never calls back into the embedder. Zero-valued
 * configuration fields select documented defaults.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum dyn_status {
  DYN_OK = 0,
  DYN_ERR_INVALID_ARGUMENT = 1,
  /* The request does not apply in the machine's current state. */
  DYN_ERR_INVALID_STATE = 2,
  /* Image, ROM, memory layout or console endpoint setup failed. */
  DYN_ERR_SETUP = 3,
  DYN_ERR_NO_MEMORY = 4,
  DYN_ERR_SYSTEM = 5,
  /* The platform, chassis, card or feature is not modeled yet. */
  DYN_ERR_UNSUPPORTED = 6,
} dyn_status;

typedef enum dyn_state {
  DYN_STOPPED = 0,
  DYN_RUNNING = 1,
  DYN_PAUSED = 2,
  /* The guest finished on its own. */
  DYN_HALTED = 3,
  /* The guest or its console failed; see dyn_machine_failure. */
  DYN_FAILED = 4,
} dyn_state;

typedef enum dyn_platform {
  DYN_C7200 = 0,
  DYN_C3600 = 1,
  DYN_C2691 = 2,
  DYN_C3725 = 3,
  DYN_C3745 = 4,
  DYN_C2600 = 5,
  DYN_C1700 = 6,
} dyn_platform;

/* A card installed in a slot before the machine starts, named like IOS
   and legacy Dynamips ("PA-FE-TX", "NM-1FE-TX", "WIC-1T"). */
typedef struct dyn_card {
  uint32_t slot;
  const char *model;
} dyn_card;

/* An Ethernet port carried over UDP, one frame per datagram. */
typedef struct dyn_udp_link {
  uint32_t slot;
  uint32_t port;
  uint16_t local_port;
  const char *remote_host;
  uint16_t remote_port;
} dyn_udp_link;

/* A byte buffer; data NULL means absent, size 0 with data set means empty. */
typedef struct dyn_bytes {
  const char *data;
  size_t size;
} dyn_bytes;

typedef struct dyn_machine_config {
  dyn_platform platform;
  /* Chassis, NPE or mainboard ("npe-400", "3640", "2621XM", "1760"). NULL
     selects the platform default. */
  const char *chassis;
  /* C7200 midplane ("vxr"). NULL selects the default. */
  const char *midplane;
  /* IOS ELF image or ZIP archive. NULL runs only the ROM. */
  const char *image;
  /* ROM microcode ELF. NULL selects the ROM built into the library. */
  const char *rom;
  /* 0 selects the platform default. */
  uint32_t ram_megabytes;
  /* 0 selects 0x2102. */
  uint16_t configuration_register;
  /* Chassis base MAC address; NULL keeps the default. */
  const uint8_t *mac_address;
  /* Existing directory holding the native nvram and bootflash files. NULL
     keeps them in memory and discards them with the machine. */
  const char *state_directory;
  /* Unix socket console path. Clients may attach and detach at any time;
     output is discarded while none is attached. */
  const char *console_socket;
  /* Telnet console port, 0 for none. Exclusive with console_socket. */
  uint16_t console_port;
  /* Telnet bind address; NULL selects 127.0.0.1. */
  const char *console_address;
  /* Configurations written into NVRAM at creation. Absent buffers keep
     the stored configuration. */
  dyn_bytes startup_config;
  dyn_bytes private_config;
  const dyn_card *cards;
  size_t card_count;
  const dyn_udp_link *links;
  size_t link_count;
} dyn_machine_config;

typedef struct dyn_machine dyn_machine;

/* Creates a stopped machine. On failure *machine is NULL and, when error is
   not NULL, it receives a NUL-terminated reason truncated to error_size. */
dyn_status dyn_machine_create(const dyn_machine_config *config,
                              dyn_machine **machine, char *error,
                              size_t error_size);

/* Cold-boots a stopped, halted or failed machine. */
dyn_status dyn_machine_start(dyn_machine *machine, char *error,
                             size_t error_size);
dyn_status dyn_machine_pause(dyn_machine *machine);
dyn_status dyn_machine_resume(dyn_machine *machine);
/* Stops execution and waits for the worker. A halted or failed machine
   keeps its state. */
dyn_status dyn_machine_stop(dyn_machine *machine);
dyn_state dyn_machine_state(const dyn_machine *machine);
/* Copies the last failure reason, NUL-terminated, and returns its full
   length. Empty unless the state is DYN_FAILED. */
size_t dyn_machine_failure(const dyn_machine *machine, char *buffer,
                           size_t size);
/* Copies the NVRAM startup and private configurations of a stopped,
   halted or failed machine into newly allocated buffers released with
   dyn_free. Absent configurations leave data NULL. */
dyn_status dyn_machine_read_config(dyn_machine *machine,
                                   dyn_bytes *startup_config,
                                   dyn_bytes *private_config, char *error,
                                   size_t error_size);
void dyn_free(const void *data);
/* Stops the machine and releases it, removing its console socket. */
void dyn_machine_destroy(dyn_machine *machine);

#ifdef __cplusplus
}
#endif

#endif
