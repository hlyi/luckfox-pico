#ifndef CONFIG_STORE_H
#define CONFIG_STORE_H

#include <stddef.h>

/* Maximum payload stored in one 32 KB fixed-size slot (32768 - 20). */
#define CONFIG_STORE_MAX_PAYLOAD 32748u

/*
 * Load the newest valid configuration into buf.
 * Returns 0 on success, -1 if no valid slot exists or on error.
 */
int config_store_load(void *buf, size_t max_size, size_t *out_len);

/*
 * Save a configuration to the alternate slot.
 * The record is built and validated in tmpfs, then copied to the slot.
 * Returns 0 on success (also when the payload is unchanged), -1 on error.
 */
int config_store_save(const void *data, size_t len);

#endif
