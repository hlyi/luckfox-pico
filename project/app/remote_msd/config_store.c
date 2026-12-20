/*
 * Two-slot configuration store for the writable userdata partition.
 *
 * Each slot is a fixed-size file (/userdata/msd_http_cfg.a or
 * msd_http_cfg.b) with a header containing a sequence number, payload length
 * and CRC32. A save
 * builds the full record in tmpfs, then overwrites the older slot directly.
 * The older valid slot stays intact if power fails during the write.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "config_store.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef CONFIG_STORE_DIR
#define CONFIG_STORE_DIR "/userdata"
#endif

#ifndef CONFIG_STORE_TMP
#define CONFIG_STORE_TMP "/run/config.tmp"
#endif

#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

#define STORE_MAGIC 0x4c464331u /* "LCF1" */
#define STORE_VERSION 1u
#define STORE_HEADER_SIZE 20u
#define STORE_SLOT_SIZE (STORE_HEADER_SIZE + CONFIG_STORE_MAX_PAYLOAD)
#define STORE_SLOT_COUNT 2
#define STORE_TMP_SIZE 1024u

struct Slot {
	int valid;
	uint32_t seq;
	size_t len;
	uint8_t data[CONFIG_STORE_MAX_PAYLOAD];
};

static uint32_t get_le32(const uint8_t *p)
{
	return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static uint32_t crc32_update(uint32_t crc, const void *data, size_t len)
{
	const uint8_t *p = data;

	while (len--) {
		int i;
		crc ^= *p++;
		for (i = 0; i < 8; i++)
			crc = (crc >> 1) ^
			      (0xedb88320u & (0u - (crc & 1u)));
	}
	return crc;
}

static uint32_t record_crc(const uint8_t *rec, size_t len)
{
	uint32_t crc = 0xffffffffu;

	crc = crc32_update(crc, rec, 16);
	crc = crc32_update(crc, rec + STORE_HEADER_SIZE, len);
	return crc ^ 0xffffffffu;
}

static int validate_record(const uint8_t *rec, size_t file_size,
			   uint32_t *seq, size_t *len,
			   const uint8_t **payload)
{
	uint32_t magic, version, plen, crc;

	if (file_size != STORE_SLOT_SIZE)
		return -1;
	magic = get_le32(rec);
	version = get_le32(rec + 4);
	if (magic != STORE_MAGIC || version != STORE_VERSION)
		return -1;
	*seq = get_le32(rec + 8);
	plen = get_le32(rec + 12);
	if (plen > CONFIG_STORE_MAX_PAYLOAD)
		return -1;
	crc = get_le32(rec + 16);
	if (crc != record_crc(rec, plen))
		return -1;
	*len = plen;
	*payload = rec + STORE_HEADER_SIZE;
	return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = read(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0) {
			errno = EIO;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0) {
			errno = EIO;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static void slot_path(unsigned idx, char *path, size_t path_size)
{
	snprintf(path, path_size, "%s/msd_http_cfg.%c", CONFIG_STORE_DIR,
		 idx == 0 ? 'a' : 'b');
}

static int load_slot(unsigned idx, struct Slot *slot, uint8_t *rec)
{
	char path[512];
	struct stat st;
	const uint8_t *payload;
	uint32_t seq;
	size_t len;
	int fd;

	memset(slot, 0, sizeof(*slot));
	slot_path(idx, path, sizeof(path));
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) < 0 || st.st_size != (off_t)STORE_SLOT_SIZE) {
		close(fd);
		return -1;
	}
	if (read_all(fd, rec, STORE_SLOT_SIZE) < 0) {
		close(fd);
		return -1;
	}
	close(fd);
	if (validate_record(rec, STORE_SLOT_SIZE, &seq, &len, &payload) < 0)
		return -1;
	slot->valid = 1;
	slot->seq = seq;
	slot->len = len;
	if (len > 0)
		memcpy(slot->data, payload, len);
	return 0;
}

static int load_best(struct Slot *slots, int *best_idx)
{
	uint8_t *rec;
	int i, best = -1;

	rec = malloc(STORE_SLOT_SIZE);
	if (!rec)
		return -1;
	for (i = 0; i < STORE_SLOT_COUNT; i++) {
		if (load_slot((unsigned)i, &slots[i], rec) < 0)
			slots[i].valid = 0;
	}
	free(rec);
	for (i = 0; i < STORE_SLOT_COUNT; i++) {
		if (!slots[i].valid)
			continue;
		if (best < 0 || slots[i].seq > slots[best].seq)
			best = i;
	}
	*best_idx = best;
	return best < 0 ? -1 : 0;
}

int config_store_load(void *buf, size_t max_size, size_t *out_len)
{
	struct Slot *slots;
	int best;
	size_t len;

	if (!buf || !out_len) {
		errno = EINVAL;
		return -1;
	}
	slots = calloc(STORE_SLOT_COUNT, sizeof(*slots));
	if (!slots) {
		errno = ENOMEM;
		return -1;
	}
	if (load_best(slots, &best) < 0) {
		free(slots);
		errno = ENOENT;
		return -1;
	}
	len = slots[best].len;
	if (len > max_size) {
		free(slots);
		errno = ENOSPC;
		return -1;
	}
	if (len > 0)
		memcpy(buf, slots[best].data, len);
	*out_len = len;
	free(slots);
	return 0;
}

static void sync_dir(const char *dir)
{
	int fd = open(dir, O_RDONLY | O_DIRECTORY);

	if (fd >= 0) {
		fsync(fd);
		close(fd);
	}
}

int config_store_save(const void *data, size_t len)
{
	struct Slot *slots;
	uint8_t *rec;
	uint8_t copy_buf[STORE_TMP_SIZE];
	const uint8_t *payload;
	uint32_t new_seq, seq;
	size_t checked_len, total;
	char path[512];
	struct stat st;
	int best, target, existed, tfd = -1, sfd = -1, ofd = -1;
	int rc = -1, saved_errno = 0;

	if ((!data && len > 0) || len > CONFIG_STORE_MAX_PAYLOAD) {
		errno = EINVAL;
		return -1;
	}
	slots = calloc(STORE_SLOT_COUNT, sizeof(*slots));
	rec = malloc(STORE_SLOT_SIZE);
	if (!slots || !rec) {
		free(slots);
		free(rec);
		errno = ENOMEM;
		return -1;
	}
	load_best(slots, &best);
	if (best >= 0 && slots[best].len == len &&
	    (len == 0 || memcmp(slots[best].data, data, len) == 0)) {
		free(slots);
		free(rec);
		return 0;
	}

	target = best < 0 ? 0 : (best == 0 ? 1 : 0);
	new_seq = best < 0 ? 1u : slots[best].seq + 1u;
	if (new_seq == 0)
		new_seq = 1u;

	memset(rec, 0, STORE_SLOT_SIZE);
	put_le32(rec, STORE_MAGIC);
	put_le32(rec + 4, STORE_VERSION);
	put_le32(rec + 8, new_seq);
	put_le32(rec + 12, (uint32_t)len);
	if (len > 0)
		memcpy(rec + STORE_HEADER_SIZE, data, len);
	put_le32(rec + 16, record_crc(rec, len));
	if (validate_record(rec, STORE_SLOT_SIZE, &seq, &checked_len, &payload) < 0) {
		free(slots);
		free(rec);
		errno = EIO;
		return -1;
	}

	/* Stage the complete record in tmpfs before touching flash. */
	tfd = open(CONFIG_STORE_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (tfd < 0) {
		saved_errno = errno;
		goto out;
	}
	if (write_all(tfd, rec, STORE_SLOT_SIZE) < 0 || fsync(tfd) < 0) {
		saved_errno = errno;
		goto out;
	}
	if (close(tfd) < 0) {
		tfd = -1;
		saved_errno = errno;
		goto out;
	}
	tfd = -1;

	slot_path((unsigned)target, path, sizeof(path));
	existed = (stat(path, &st) == 0);
	sfd = open(CONFIG_STORE_TMP, O_RDONLY);
	if (sfd < 0) {
		saved_errno = errno;
		goto out;
	}
	{
		int flags = O_WRONLY | O_CREAT;
		if (!existed || st.st_size != (off_t)STORE_SLOT_SIZE)
			flags |= O_TRUNC;
		ofd = open(path, flags, 0644);
	}
	if (ofd < 0) {
		saved_errno = errno;
		goto out;
	}

	total = 0;
	while (total < STORE_SLOT_SIZE) {
		ssize_t n = read(sfd, copy_buf, sizeof(copy_buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			saved_errno = errno;
			goto out;
		}
		if (n == 0) {
			saved_errno = EIO;
			goto out;
		}
		if (write_all(ofd, copy_buf, (size_t)n) < 0) {
			saved_errno = errno;
			goto out;
		}
		total += (size_t)n;
	}
	if (fsync(ofd) < 0) {
		saved_errno = errno;
		goto out;
	}
	if (close(ofd) < 0) {
		ofd = -1;
		saved_errno = errno;
		goto out;
	}
	ofd = -1;
	if (!existed)
		sync_dir(CONFIG_STORE_DIR);
	rc = 0;

out:
	if (tfd >= 0)
		close(tfd);
	if (sfd >= 0)
		close(sfd);
	if (ofd >= 0)
		close(ofd);
	free(slots);
	free(rec);
	unlink(CONFIG_STORE_TMP);
	if (rc < 0)
		errno = saved_errno ? saved_errno : EIO;
	return rc;
}
