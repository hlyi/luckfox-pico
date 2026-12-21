/*
 * JSON configuration for msd_http.
 *
 * Payload format:
 *   {"urls":[{"name":"...","url":"http://...","mode":"cdrom"}],
 *    "last_used":"http://..."}  (http://, https://, or file:// URLs)
 *
 * The payload is stored by config_store in msd_http_cfg.a / msd_http_cfg.b.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "msd_config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct JsonParser {
	const char *p;
	const char *end;
};

static void jp_skip_ws(struct JsonParser *j)
{
	while (j->p < j->end) {
		char ch = *j->p;
		if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
			break;
		j->p++;
	}
}

static int jp_expect(struct JsonParser *j, char ch)
{
	jp_skip_ws(j);
	if (j->p >= j->end || *j->p != ch)
		return -1;
	j->p++;
	return 0;
}

static int hex_value(char ch)
{
	if (ch >= '0' && ch <= '9')
		return ch - '0';
	if (ch >= 'a' && ch <= 'f')
		return ch - 'a' + 10;
	if (ch >= 'A' && ch <= 'F')
		return ch - 'A' + 10;
	return -1;
}

static int out_byte(char *out, size_t outsz, size_t *n, unsigned char b)
{
	if (*n + 1 >= outsz)
		return -1;
	out[(*n)++] = (char)b;
	return 0;
}

static int out_utf8(char *out, size_t outsz, size_t *n, unsigned cp)
{
	if (cp < 0x80)
		return out_byte(out, outsz, n, (unsigned char)cp);
	if (cp < 0x800) {
		if (out_byte(out, outsz, n, (unsigned char)(0xc0 | (cp >> 6))) < 0)
			return -1;
		return out_byte(out, outsz, n, (unsigned char)(0x80 | (cp & 0x3f)));
	}
	if (cp < 0x10000) {
		if (out_byte(out, outsz, n, (unsigned char)(0xe0 | (cp >> 12))) < 0 ||
		    out_byte(out, outsz, n,
			     (unsigned char)(0x80 | ((cp >> 6) & 0x3f))) < 0)
			return -1;
		return out_byte(out, outsz, n, (unsigned char)(0x80 | (cp & 0x3f)));
	}
	if (out_byte(out, outsz, n, (unsigned char)(0xf0 | (cp >> 18))) < 0 ||
	    out_byte(out, outsz, n,
		     (unsigned char)(0x80 | ((cp >> 12) & 0x3f))) < 0 ||
	    out_byte(out, outsz, n,
		     (unsigned char)(0x80 | ((cp >> 6) & 0x3f))) < 0)
		return -1;
	return out_byte(out, outsz, n, (unsigned char)(0x80 | (cp & 0x3f)));
}

static int jp_string(struct JsonParser *j, char *out, size_t outsz)
{
	size_t n = 0;

	if (j->p >= j->end || *j->p != '"')
		return -1;
	j->p++;
	while (j->p < j->end) {
		unsigned char ch = (unsigned char)*j->p++;

		if (ch == '"') {
			if (n >= outsz)
				return -1;
			out[n] = '\0';
			return 0;
		}
		if (ch < 0x20)
			return -1;
		if (ch == '\\') {
			if (j->p >= j->end)
				return -1;
			ch = (unsigned char)*j->p++;
			switch (ch) {
			case '"':
			case '\\':
			case '/':
				break;
			case 'b':
				ch = '\b';
				break;
			case 'f':
				ch = '\f';
				break;
			case 'n':
				ch = '\n';
				break;
			case 'r':
				ch = '\r';
				break;
			case 't':
				ch = '\t';
				break;
			case 'u': {
				unsigned cp = 0;
				int i;

				if (j->end - j->p < 4)
					return -1;
				for (i = 0; i < 4; i++) {
					int v = hex_value(j->p[i]);
					if (v < 0)
						return -1;
					cp = (cp << 4) | (unsigned)v;
				}
				j->p += 4;
				if (cp == 0 || (cp >= 0xd800 && cp <= 0xdfff))
					return -1;
				if (out_utf8(out, outsz, &n, cp) < 0)
					return -1;
				continue;
			}
			default:
				return -1;
			}
		}
		if (out_byte(out, outsz, &n, ch) < 0)
			return -1;
	}
	return -1;
}

static int valid_name(const char *s)
{
	const unsigned char *p;
	size_t len;

	if (!s || !s[0])
		return 0;
	len = strlen(s);
	if (len >= MSD_CONFIG_MAX_NAME)
		return 0;
	for (p = (const unsigned char *)s; *p; p++) {
		if (*p < 0x20 || *p == 0x7f)
			return 0;
	}
	return 1;
}

static int valid_mode(const char *s)
{
	return s && (strcmp(s, "cdrom") == 0 || strcmp(s, "disk") == 0);
}

const char *msd_config_guess_mode(const char *url)
{
	const char *end, *dot, *p;

	if (!url)
		return "disk";
	end = url;
	while (*end && *end != '?' && *end != '#')
		end++;
	dot = NULL;
	for (p = url; p < end; p++) {
		if (*p == '/')
			dot = NULL;
		else if (*p == '.')
			dot = p;
	}
	if (dot && end - dot == 4 &&
	    (strncasecmp(dot + 1, "iso", 3) == 0 ||
	     strncasecmp(dot + 1, "udf", 3) == 0))
		return "cdrom";
	return "disk";
}

static int valid_url(const char *s)
{
	const unsigned char *p;
	const char *auth;
	size_t len;

	if (!s || !s[0])
		return 0;
	if (strncasecmp(s, "file://", 7) == 0) {
		auth = s + 7;
		if (*auth != '/') {
			if (strncasecmp(auth, "localhost/", 10) == 0)
				auth += 9;
			else
				return 0;
		}
		if (auth[0] != '/' || auth[1] == '\0')
			return 0;
	} else if (strncasecmp(s, "https://", 8) == 0) {
		auth = s + 8;
	} else if (strncasecmp(s, "http://", 7) == 0) {
		auth = s + 7;
	} else {
		return 0;
	}
	if (strncasecmp(s, "file://", 7) != 0 &&
	    (*auth == '\0' || *auth == '/' || *auth == '?' || *auth == '#'))
		return 0;
	len = strlen(s);
	if (len >= MSD_CONFIG_MAX_URL)
		return 0;
	for (p = (const unsigned char *)s; *p; p++) {
		if (*p <= 0x20 || *p == 0x7f)
			return 0;
	}
	return 1;
}

void msd_config_init(struct MsdConfig *c)
{
	if (!c)
		return;
	memset(c, 0, sizeof(*c));
}

void msd_config_free(struct MsdConfig *c)
{
	size_t i;

	if (!c)
		return;
	for (i = 0; i < c->count; i++) {
		free(c->entries[i].name);
		free(c->entries[i].url);
	}
	free(c->entries);
	memset(c, 0, sizeof(*c));
}

int msd_config_contains(const struct MsdConfig *c, const char *url)
{
	size_t i;

	if (!c || !url)
		return 0;
	for (i = 0; i < c->count; i++) {
		if (strcmp(c->entries[i].url, url) == 0)
			return 1;
	}
	return 0;
}

const char *msd_config_url_mode(const struct MsdConfig *c, const char *url)
{
	size_t i;

	if (c && url) {
		for (i = 0; i < c->count; i++) {
			if (strcmp(c->entries[i].url, url) == 0)
				return c->entries[i].mode;
		}
	}
	return msd_config_guess_mode(url);
}

int msd_config_set_last(struct MsdConfig *c, const char *url)
{
	if (!c || !url) {
		errno = EINVAL;
		return -1;
	}
	if (url[0] == '\0') {
		c->last_used[0] = '\0';
		return 0;
	}
	if (!msd_config_contains(c, url) || strlen(url) >= sizeof(c->last_used)) {
		errno = ENOENT;
		return -1;
	}
	strcpy(c->last_used, url);
	return 0;
}

static int add_entry(struct MsdConfig *c, const char *name, const char *url,
		     const char *mode)
{
	struct MsdConfigEntry *entries;
	char *name_copy, *url_copy;
	const char *use_mode = mode ? mode : msd_config_guess_mode(url);

	if (c->count >= MSD_CONFIG_MAX_URLS) {
		errno = E2BIG;
		return -1;
	}
	if (!valid_name(name) || !valid_url(url) || !valid_mode(use_mode)) {
		errno = EINVAL;
		return -1;
	}
	if (msd_config_contains(c, url)) {
		errno = EEXIST;
		return -1;
	}
	name_copy = strdup(name);
	url_copy = strdup(url);
	if (!name_copy || !url_copy) {
		free(name_copy);
		free(url_copy);
		errno = ENOMEM;
		return -1;
	}
	entries = realloc(c->entries, (c->count + 1) * sizeof(*entries));
	if (!entries) {
		free(name_copy);
		free(url_copy);
		errno = ENOMEM;
		return -1;
	}
	c->entries = entries;
	c->entries[c->count].name = name_copy;
	c->entries[c->count].url = url_copy;
	snprintf(c->entries[c->count].mode,
		 sizeof(c->entries[c->count].mode), "%s", use_mode);
	c->count++;
	return 0;
}

static int parse_urls(struct JsonParser *j, struct MsdConfig *c)
{
	if (jp_expect(j, '[') < 0)
		return -1;
	jp_skip_ws(j);
	if (j->p < j->end && *j->p == ']') {
		j->p++;
		return 0;
	}
	for (;;) {
		char name[MSD_CONFIG_MAX_NAME];
		char url[MSD_CONFIG_MAX_URL];
		char mode[16];
		int have_name = 0, have_url = 0, have_mode = 0;

		if (jp_expect(j, '{') < 0)
			return -1;
		jp_skip_ws(j);
		if (j->p >= j->end || *j->p == '}')
			return -1;
		for (;;) {
			char key[32];

			if (jp_string(j, key, sizeof(key)) < 0 ||
			    jp_expect(j, ':') < 0)
				return -1;
			if (strcmp(key, "name") == 0) {
				if (have_name ||
				    jp_string(j, name, sizeof(name)) < 0)
					return -1;
				have_name = 1;
			} else if (strcmp(key, "url") == 0) {
				if (have_url ||
				    jp_string(j, url, sizeof(url)) < 0)
					return -1;
				have_url = 1;
			} else if (strcmp(key, "mode") == 0) {
				if (have_mode ||
				    jp_string(j, mode, sizeof(mode)) < 0)
					return -1;
				have_mode = 1;
			} else {
				return -1;
			}
			jp_skip_ws(j);
			if (j->p >= j->end)
				return -1;
			if (*j->p == ',') {
				j->p++;
				continue;
			}
			if (*j->p == '}') {
				j->p++;
				break;
			}
			return -1;
		}
		if (!have_name || !have_url ||
		    add_entry(c, name, url, have_mode ? mode : NULL) < 0)
			return -1;
		jp_skip_ws(j);
		if (j->p >= j->end)
			return -1;
		if (*j->p == ',') {
			j->p++;
			continue;
		}
		if (*j->p == ']') {
			j->p++;
			return 0;
		}
		return -1;
	}
}

int msd_config_from_json(struct MsdConfig *c, const char *json, size_t len)
{
	struct JsonParser j;
	int have_urls = 0, have_last = 0;

	if (!c || !json) {
		errno = EINVAL;
		return -1;
	}
	j.p = json;
	j.end = json + len;
	if (jp_expect(&j, '{') < 0)
		goto fail;
	jp_skip_ws(&j);
	if (j.p < j.end && *j.p == '}') {
		j.p++;
	} else {
		for (;;) {
			char key[32];

			if (jp_string(&j, key, sizeof(key)) < 0 ||
			    jp_expect(&j, ':') < 0)
				goto fail;
			if (strcmp(key, "urls") == 0) {
				if (have_urls || parse_urls(&j, c) < 0)
					goto fail;
				have_urls = 1;
			} else if (strcmp(key, "last_used") == 0) {
				if (have_last ||
				    jp_string(&j, c->last_used,
					      sizeof(c->last_used)) < 0)
					goto fail;
				have_last = 1;
			} else {
				goto fail;
			}
			jp_skip_ws(&j);
			if (j.p >= j.end)
				goto fail;
			if (*j.p == ',') {
				j.p++;
				continue;
			}
			if (*j.p == '}') {
				j.p++;
				break;
			}
			goto fail;
		}
	}
	jp_skip_ws(&j);
	if (j.p != j.end)
		goto fail;
	if (c->last_used[0] && !msd_config_contains(c, c->last_used))
		c->last_used[0] = '\0';
	errno = 0;
	return 0;

fail:
	msd_config_free(c);
	errno = EINVAL;
	return -1;
}

static int append_bytes(char *buf, size_t bufsz, size_t *off,
			const char *s, size_t len)
{
	if (*off >= bufsz || len > bufsz - 1 - *off) {
		errno = ENOSPC;
		return -1;
	}
	memcpy(buf + *off, s, len);
	*off += len;
	buf[*off] = '\0';
	return 0;
}

static int append_json_string(char *buf, size_t bufsz, size_t *off,
			      const char *s)
{
	const unsigned char *p;

	if (append_bytes(buf, bufsz, off, "\"", 1) < 0)
		return -1;
	for (p = (const unsigned char *)s; *p; p++) {
		char esc[8];
		const char *rep = NULL;
		size_t rlen = 1;

		switch (*p) {
		case '"':
			rep = "\\\"";
			rlen = 2;
			break;
		case '\\':
			rep = "\\\\";
			rlen = 2;
			break;
		case '\b':
			rep = "\\b";
			rlen = 2;
			break;
		case '\f':
			rep = "\\f";
			rlen = 2;
			break;
		case '\n':
			rep = "\\n";
			rlen = 2;
			break;
		case '\r':
			rep = "\\r";
			rlen = 2;
			break;
		case '\t':
			rep = "\\t";
			rlen = 2;
			break;
		default:
			if (*p < 0x20) {
				snprintf(esc, sizeof(esc), "\\u%04x", *p);
				rep = esc;
				rlen = 6;
			}
			break;
		}
		if (rep) {
			if (append_bytes(buf, bufsz, off, rep, rlen) < 0)
				return -1;
		} else if (append_bytes(buf, bufsz, off,
					(const char *)p, 1) < 0) {
			return -1;
		}
	}
	return append_bytes(buf, bufsz, off, "\"", 1);
}

int msd_config_to_json(const struct MsdConfig *c, char *buf, size_t bufsz)
{
	size_t off = 0, i;

	if (!c || !buf || bufsz == 0) {
		errno = EINVAL;
		return -1;
	}
	buf[0] = '\0';
	if (append_bytes(buf, bufsz, &off, "{\"urls\":[", 9) < 0)
		return -1;
	for (i = 0; i < c->count; i++) {
		if (i && append_bytes(buf, bufsz, &off, ",", 1) < 0)
			return -1;
		if (append_bytes(buf, bufsz, &off, "{\"name\":", 8) < 0 ||
		    append_json_string(buf, bufsz, &off,
				       c->entries[i].name) < 0 ||
		    append_bytes(buf, bufsz, &off, ",\"url\":", 7) < 0 ||
		    append_json_string(buf, bufsz, &off,
				       c->entries[i].url) < 0 ||
		    append_bytes(buf, bufsz, &off, ",\"mode\":", 8) < 0 ||
		    append_json_string(buf, bufsz, &off,
				       c->entries[i].mode) < 0 ||
		    append_bytes(buf, bufsz, &off, "}", 1) < 0)
			return -1;
	}
	if (append_bytes(buf, bufsz, &off, "],\"last_used\":", 14) < 0 ||
	    append_json_string(buf, bufsz, &off, c->last_used) < 0 ||
	    append_bytes(buf, bufsz, &off, "}", 1) < 0)
		return -1;
	return (int)off;
}
