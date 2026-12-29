/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_config.h -- thread-safe in-process /dev/shm/mib3shim.cfg store.
 *
 * Never calls setenv(): mutating glibc's global environ in a multi-threaded
 * vendor process (carplay, FailureAction=reboot-immediate) is a UAF crash
 * hazard. All MIB3_SHIM_* knobs live in a spinlock-protected table here,
 * populated from /dev/shm/mib3shim.cfg with read-only getenv() fallback.
 * ==========================================================================*/
#ifndef MIB3_SHIM_CONFIG_H
#define MIB3_SHIM_CONFIG_H

#include "shim_platform.h"

#define SHIM_CONFIG_DEFAULT_PATH "/dev/shm/mib3shim.cfg"
#define SHIM_CONFIG_MAX_ENTRIES  64
#define SHIM_CONFIG_KEY_MAX      48
#define SHIM_CONFIG_VAL_MAX      256

/* Reload config file if its content hash changed. Thread-safe. */
void   shim_config_load_if_changed(void);

/* Copy setting value into outBuf. Returns 1 if present (non-null), 0 if absent.
 * Checks the in-process table first, then falls back to read-only getenv(). */
int    shim_config_get(const char *key, char *outBuf, unsigned long outCap);

/* Update a MIB3_SHIM_* entry in-process without calling setenv(). Returns 1 on
 * success, 0 if key is invalid or table is full. */
int    shim_config_set(const char *key, const char *value);

/* Typed getters over shim_config_get(). */
int    shim_config_has(const char *key);
int    shim_config_flag(const char *key, int defaultValue);
word64 shim_config_number(const char *key, word64 defaultValue);

/* Activation gate: MIB3_SHIM_GATE primary, /tmp/USB/PORT1..8 fallback. */
int    activation_gate_is_open(void);

#if defined(SHIM_HOST_TEST)
void   shim_config_set_path_for_test(const char *path);
void   shim_config_reset_for_test(void);
#endif

#endif /* MIB3_SHIM_CONFIG_H */
