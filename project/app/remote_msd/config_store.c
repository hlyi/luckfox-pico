/*
 * Configuration store for the writable userdata partition.
 *
 * The file (/userdata/etc/msd_http.cfg) contains only the JSON configuration.
 * It has no header, checksum, sequence number, or padding. A save first writes
 * a temporary file in tmpfs (/run/config.tmp), syncs it, then copies the JSON
 * once into the target file on the userdata partition. A rename across tmpfs
 * and UBIFS is not possible, because they are different filesystems.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "config_store.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef CONFIG_STORE_DIR
#define CONFIG_STORE_DIR "/userdata/etc"
#endif

#ifndef CONFIG_STORE_FILE
#define CONFIG_STORE_FILE CONFIG_STORE_DIR "/msd_http.cfg"
#endif

#ifndef CONFIG_STORE_TMP
#define CONFIG_STORE_TMP "/run/config.tmp"
#endif

#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

static void sync_dir(const char *dir)
{
	int fd = open(dir, O_RDONLY | O_DIRECTORY);

	if (fd >= 0) {
		fsync(fd);
		close(fd);
	}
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

int config_store_load(void *buf, size_t max_size, size_t *out_len)
{
	uint8_t *p = buf;
	size_t total = 0;
	int saved_errno;
	int fd;

	if (!buf || !out_len) {
		errno = EINVAL;
		return -1;
	}
	fd = open(CONFIG_STORE_FILE, O_RDONLY);
	if (fd < 0)
		return -1;
	for (;;) {
		ssize_t n;

		if (total == max_size) {
			uint8_t extra;

			n = read(fd, &extra, 1);
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0) {
				saved_errno = errno;
				close(fd);
				errno = saved_errno;
				return -1;
			}
			if (n > 0) {
				close(fd);
				errno = ENOSPC;
				return -1;
			}
			break;
		}
		n = read(fd, p + total, max_size - total);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			saved_errno = errno;
			close(fd);
			errno = saved_errno;
			return -1;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	close(fd);
	*out_len = total;
	return 0;
}

int config_store_save(const void *data, size_t len)
{
	uint8_t copy_buf[4096];
	size_t total = 0;
	int saved_errno;
	int tfd = -1, ofd = -1, sfd = -1;
	int rc = -1;

	if ((!data && len > 0) || len > CONFIG_STORE_MAX_PAYLOAD) {
		errno = EINVAL;
		return -1;
	}
	if (mkdir(CONFIG_STORE_DIR, 0755) < 0 && errno != EEXIST)
		return -1;

	/* Stage the complete JSON in tmpfs before writing to flash. */
	tfd = open(CONFIG_STORE_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (tfd < 0)
		return -1;
	if (len > 0 && write_all(tfd, data, len) < 0) {
		saved_errno = errno;
		goto out;
	}
	if (fsync(tfd) < 0) {
		saved_errno = errno;
		goto out;
	}
	if (close(tfd) < 0) {
		tfd = -1;
		saved_errno = errno;
		goto out;
	}
	tfd = -1;

	sfd = open(CONFIG_STORE_TMP, O_RDONLY);
	if (sfd < 0) {
		saved_errno = errno;
		goto out;
	}
	ofd = open(CONFIG_STORE_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (ofd < 0) {
		saved_errno = errno;
		goto out;
	}

	while (total < len) {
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
		if ((size_t)n > len - total)
			n = (ssize_t)(len - total);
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
	sync_dir(CONFIG_STORE_DIR);
	rc = 0;

out:
	if (tfd >= 0)
		close(tfd);
	if (sfd >= 0)
		close(sfd);
	if (ofd >= 0)
		close(ofd);
	unlink(CONFIG_STORE_TMP);
	if (rc < 0)
		errno = saved_errno ? saved_errno : EIO;
	return rc;
}
