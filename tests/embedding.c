/* C consumer of the embedding API: header usability and error contracts. */
#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <dynamips/dynamips.h>

static int check(int condition, const char *message) {
  if (!condition)
    fprintf(stderr, "embedding test: %s\n", message);
  return condition;
}

static dyn_state wait_for_end(const dyn_machine *machine) {
  struct timespec pause = {0, 10 * 1000 * 1000};
  for (int i = 0; i < 3000; i++) {
    dyn_state state = dyn_machine_state(machine);
    if (state == DYN_HALTED || state == DYN_FAILED)
      return state;
    nanosleep(&pause, NULL);
  }
  return dyn_machine_state(machine);
}

int main(void) {
  char error[256];
  /* A failed create must clear a caller's stale handle. */
  char stale;
  dyn_machine *machine = (dyn_machine *)(void *)&stale;
  dyn_c7200_config config = {0};
  config.image = "/nonexistent/ios.bin";
  if (!check(dyn_c7200_create(&config, &machine, error, sizeof error) ==
                     DYN_ERR_SETUP &&
                 machine == NULL && strstr(error, "/nonexistent"),
             "missing image is a setup error naming the file"))
    return 1;
  config.image = NULL;
  config.ram_megabytes = 4096;
  if (!check(dyn_c7200_create(&config, &machine, NULL, 0) == DYN_ERR_SETUP,
             "oversized RAM is rejected"))
    return 1;
  if (!check(dyn_c7200_create(NULL, &machine, NULL, 0) ==
                 DYN_ERR_INVALID_ARGUMENT,
             "a null config is an invalid argument"))
    return 1;
  config.ram_megabytes = 0;
  if (!check(dyn_c7200_create(&config, &machine, error, sizeof error) ==
                     DYN_OK &&
                 machine && dyn_machine_state(machine) == DYN_STOPPED,
             "create a stopped ROM-only machine"))
    return 1;
  int passed =
      check(dyn_machine_pause(machine) == DYN_ERR_INVALID_STATE,
            "a stopped machine cannot pause") &&
      check(dyn_machine_start(machine, error, sizeof error) == DYN_OK,
            "start the ROM") &&
      check(wait_for_end(machine) == DYN_FAILED &&
                dyn_machine_failure(machine, error, sizeof error) > 0 &&
                error[0] != '\0',
            "a ROM without IOS fails with a reason") &&
      check(dyn_machine_stop(machine) == DYN_OK &&
                dyn_machine_state(machine) == DYN_FAILED,
            "stop keeps a finished state");
  dyn_machine_destroy(machine);
  dyn_machine_destroy(NULL);
  if (!passed)
    return 1;
  puts("embedding: C header, setup errors, failure reporting and stop passed");
  return 0;
}
