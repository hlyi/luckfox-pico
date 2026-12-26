#ifndef CONFIG_STORE_H
#define CONFIG_STORE_H

#include <stddef.h>

/* Maximum configuration file size. */
#define CONFIG_STORE_MAX_PAYLOAD 32748u

/*
 * Load the saved configuration JSON into buf.
 * Returns 0 on success, -1 if no configuration exists or on error.
 */
int config_store_load(void *buf, size_t max_size, size_t *out_len);

/*
 * Save configuration JSON to /userdata/etc/msd_http.cfg.
 * The file contains only the JSON bytes, with no header or padding.
 * Data is written to tmpfs (/run/config.tmp), synced, then copied once to
 * the target file. Returns 0 on success, -1 on error.
 */
int config_store_save(const void *data, size_t len);

#endif
