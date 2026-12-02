#ifndef DYNAMIPS_LEGACY_RUNTIME_H
#define DYNAMIPS_LEGACY_RUNTIME_H

/* Process-global runtime of the legacy C core and its executable. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum dyn_result {
  DYN_OK = 0,
  DYN_ERR_INVALID_ARGUMENT = -1,
  DYN_ERR_NOT_INITIALIZED = -2,
  DYN_ERR_ALREADY_INITIALIZED = -3,
  DYN_ERR_OUT_OF_MEMORY = -4,
  DYN_ERR_CREATE_FAILED = -5,
  DYN_ERR_START_FAILED = -6,
  DYN_ERR_STOP_FAILED = -7,
  DYN_ERR_INTERNAL = -8,
  DYN_ERR_BINDING_FAILED = -9,
  DYN_ERR_UNSUPPORTED = -10,
  DYN_ERR_IO = -11,
  DYN_ERR_INVALID_STATE = -12,
} dyn_result;

const char *dyn_result_message(dyn_result result);

dyn_result dyn_runtime_init(int argc, char *argv[]);
dyn_result dyn_runtime_init_embedded(void);
void dyn_runtime_shutdown(void);
int dyn_runtime_is_initialized(void);

#ifdef __cplusplus
}
#endif

#endif
