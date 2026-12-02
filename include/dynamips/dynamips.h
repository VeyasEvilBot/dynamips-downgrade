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

typedef struct dyn_c7200_config {
  /* IOS ELF image or ZIP archive. NULL runs only the ROM. */
  const char *image;
  /* ROM microcode ELF. NULL selects the ROM built into the library. */
  const char *rom;
  /* Unix socket path for the console. NULL runs without one. Clients may
     attach and detach at any time; output is discarded while none is
     attached. */
  const char *console_socket;
  /* NPE-400 RAM, 1 to 320. 0 selects 256. */
  uint32_t ram_megabytes;
  /* 0 selects 0x2102. */
  uint16_t configuration_register;
} dyn_c7200_config;

typedef struct dyn_machine dyn_machine;

/* Creates a stopped C7200. On failure *machine is NULL and, when error is
   not NULL, it receives a NUL-terminated reason truncated to error_size. */
dyn_status dyn_c7200_create(const dyn_c7200_config *config,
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
/* Stops the machine and releases it, removing its console socket. */
void dyn_machine_destroy(dyn_machine *machine);

#ifdef __cplusplus
}
#endif

#endif
