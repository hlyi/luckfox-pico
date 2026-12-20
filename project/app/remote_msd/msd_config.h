#ifndef MSD_CONFIG_H
#define MSD_CONFIG_H

#include <stddef.h>

#define MSD_CONFIG_MAX_URLS 128
#define MSD_CONFIG_MAX_URL 2048
#define MSD_CONFIG_MAX_NAME 128

struct MsdConfigEntry {
	char *name;
	char *url;
	char mode[8];
};

struct MsdConfig {
	struct MsdConfigEntry *entries;
	size_t count;
	char last_used[MSD_CONFIG_MAX_URL];
};

void msd_config_init(struct MsdConfig *c);
const char *msd_config_guess_mode(const char *url);
void msd_config_free(struct MsdConfig *c);
int msd_config_from_json(struct MsdConfig *c, const char *json, size_t len);
int msd_config_to_json(const struct MsdConfig *c, char *buf, size_t bufsz);
int msd_config_contains(const struct MsdConfig *c, const char *url);
int msd_config_set_last(struct MsdConfig *c, const char *url);
const char *msd_config_url_mode(const struct MsdConfig *c, const char *url);

#endif
