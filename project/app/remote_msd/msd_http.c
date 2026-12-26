/*
 * msd_http - expose media stored at an HTTP(S) URL or local file as a USB CD-ROM.
 *
 * Flow:
 *   1. Probe the URL for its size (HTTP HEAD, or Range: bytes=0-0), or stat
 *      the local file for file:// URLs.
 *   2. Serve the URL as a read-only NBD device (/dev/nbd0). HTTP(S) reads use
 *      Range requests with a small block cache; file:// reads use pread().
 *   3. Point the USB mass storage gadget (configfs) at /dev/nbd0 with
 *      cdrom=1 (CD-ROM) or cdrom=0 (disk), ro=1 and bind it to the UDC.
 *
 * http://, https://, and file:// URLs are supported. HTTPS verifies the
 * server certificate and host name against the system CA bundle.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/nbd.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include "config_store.h"
#include "msd_config.h"

#ifndef NBD_CMD_READ
#define NBD_CMD_READ 0
#define NBD_CMD_WRITE 1
#define NBD_CMD_DISC 2
#define NBD_CMD_FLUSH 3
#define NBD_CMD_TRIM 4
#endif

#define NBD_REQ_MAGIC 0x25609513u
#define NBD_REP_MAGIC 0x67446698u

#define HTTP_TIMEOUT_SEC 20
#define MAX_NBD_REQ_LEN (8 * 1024 * 1024)

static volatile sig_atomic_t g_stop = 0;

static void log_msg(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("msd_http: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	fflush(stderr);
	va_end(ap);
}

static char g_media_error[512];

static void set_media_error(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_media_error, sizeof(g_media_error), fmt, ap);
	va_end(ap);
}

/* ------------------------------------------------------------------ */
/* URL + minimal HTTP/1.1 range client                                */
/* ------------------------------------------------------------------ */

struct Url {
	char scheme[8];
	char host[256];
	int port;
	int https;
	int local;
	char path[1024];
};

static int parse_file_path(const char *s, struct Url *u)
{
	const char *p = s + 7; /* after file:// */
	size_t i, j = 0;

	if (*p != '/') {
		if (strncasecmp(p, "localhost/", 10) == 0)
			p += 9; /* leave the slash before the path */
		else {
			log_msg("file:// URL must be file:///absolute/path: %s", s);
			return -1;
		}
	}
	for (i = 0; p[i]; i++) {
		int ch = (unsigned char)p[i];
		if (ch == '%') {
			char hex[3];
			if (!p[i + 1] || !p[i + 2] ||
			    !isxdigit((unsigned char)p[i + 1]) ||
			    !isxdigit((unsigned char)p[i + 2])) {
				log_msg("bad percent escape in file URL");
				return -1;
			}
			hex[0] = p[i + 1];
			hex[1] = p[i + 2];
			hex[2] = '\0';
			ch = (int)strtol(hex, NULL, 16);
			i += 2;
		}
		if (ch == 0 || ch < 0x20 || ch == 0x7f) {
			log_msg("bad character in file URL path");
			return -1;
		}
		if (j + 1 >= sizeof(u->path)) {
			log_msg("file URL path too long");
			return -1;
		}
		u->path[j++] = (char)ch;
	}
	u->path[j] = '\0';
	if (u->path[0] != '/' || u->path[1] == '\0') {
		log_msg("file:// URL needs a file path");
		return -1;
	}
	return 0;
}

static int parse_url(const char *s, struct Url *u)
{
	const char *p, *slash, *at;
	size_t n;

	memset(u, 0, sizeof(*u));
	p = strstr(s, "://");
	if (!p) {
		log_msg("bad URL (missing scheme): %s", s);
		return -1;
	}
	n = (size_t)(p - s);
	if (n >= sizeof(u->scheme)) {
		log_msg("URL scheme too long");
		return -1;
	}
	memcpy(u->scheme, s, n);
	u->scheme[n] = '\0';
	if (strcasecmp(u->scheme, "file") == 0) {
		u->local = 1;
		return parse_file_path(s, u);
	}
	if (strcasecmp(u->scheme, "http") != 0 &&
	    strcasecmp(u->scheme, "https") != 0) {
		log_msg("only http://, https://, and file:// URLs are supported, got %s://",
			u->scheme);
		return -1;
	}
	u->https = strcasecmp(u->scheme, "https") == 0;
	p += 3;

	slash = strchr(p, '/');
	if (!slash)
		slash = p + strlen(p);
	/* optional userinfo@ */
	at = memchr(p, '@', (size_t)(slash - p));
	if (at)
		p = at + 1;

	if (slash == p) {
		log_msg("URL has no host");
		return -1;
	}

	/* host[:port], allow [ipv6] */
	{
		const char *host_end = slash;
		const char *colon = NULL;
		if (*p == '[') {
			const char *rb = memchr(p, ']', (size_t)(slash - p));
			if (!rb) {
				log_msg("bad IPv6 literal in URL");
				return -1;
			}
			if (rb + 1 < slash && rb[1] == ':')
				colon = rb + 1;
			p++;
			host_end = rb;
		} else {
			colon = memchr(p, ':', (size_t)(slash - p));
			if (colon)
				host_end = colon;
		}
		n = (size_t)(host_end - p);
		if (n == 0 || n >= sizeof(u->host)) {
			log_msg("bad host in URL");
			return -1;
		}
		memcpy(u->host, p, n);
		u->host[n] = '\0';
		u->port = u->https ? 443 : 80;
		if (colon && colon < slash) {
			long v = strtol(colon + 1, NULL, 10);
			if (v <= 0 || v > 65535) {
				log_msg("bad port in URL");
				return -1;
			}
			u->port = (int)v;
		}
	}

	if (*slash == '/') {
		if (strlen(slash) >= sizeof(u->path)) {
			log_msg("URL path too long");
			return -1;
		}
		strcpy(u->path, slash);
	} else {
		strcpy(u->path, "/");
	}
	return 0;
}

struct Conn {
	int fd;
	SSL *ssl;
	unsigned char buf[8192];
	size_t pos, len;
};

#define TLS_CA_FILE "/etc/ssl/cert.pem"
#define TLS_CA_FILE_ALT "/etc/ssl/certs/ca-certificates.crt"

static SSL_CTX *g_ssl_ctx;
static pthread_mutex_t g_ssl_ctx_lock = PTHREAD_MUTEX_INITIALIZER;

static void tls_log_errors(const char *what, const char *host)
{
	unsigned long err;
	char msg[256];
	int logged = 0;

	while ((err = ERR_get_error()) != 0) {
		ERR_error_string_n(err, msg, sizeof(msg));
		log_msg("%s for %s: %s", what, host, msg);
		logged = 1;
	}
	if (!logged)
		log_msg("%s for %s failed", what, host);
}

static SSL_CTX *tls_ctx_get(void)
{
	SSL_CTX *ctx;
	const char *ca;

	pthread_mutex_lock(&g_ssl_ctx_lock);
	if (g_ssl_ctx) {
		ctx = g_ssl_ctx;
		pthread_mutex_unlock(&g_ssl_ctx_lock);
		return ctx;
	}

	ctx = SSL_CTX_new(TLS_client_method());
	if (!ctx) {
		set_media_error("cannot create TLS context");
		tls_log_errors("SSL_CTX_new", "TLS");
		pthread_mutex_unlock(&g_ssl_ctx_lock);
		return NULL;
	}
	SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
	SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
	SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

	ca = getenv("SSL_CERT_FILE");
	if (!ca || !ca[0]) {
		if (access(TLS_CA_FILE, R_OK) == 0)
			ca = TLS_CA_FILE;
		else
			ca = TLS_CA_FILE_ALT;
	}
	ERR_clear_error();
	if (SSL_CTX_load_verify_locations(ctx, ca, NULL) != 1) {
		set_media_error("cannot load CA certificates from %s", ca);
		log_msg("cannot load CA certificates from %s", ca);
		tls_log_errors("TLS CA load", ca);
		SSL_CTX_free(ctx);
		pthread_mutex_unlock(&g_ssl_ctx_lock);
		return NULL;
	}

	g_ssl_ctx = ctx;
	pthread_mutex_unlock(&g_ssl_ctx_lock);
	return ctx;
}

static int tls_host_is_ip(const char *host)
{
	struct in_addr a4;
	struct in6_addr a6;

	return inet_pton(AF_INET, host, &a4) == 1 ||
		inet_pton(AF_INET6, host, &a6) == 1;
}

static void conn_init(struct Conn *c)
{
	c->fd = -1;
	c->ssl = NULL;
	c->pos = c->len = 0;
}

static void conn_close(struct Conn *c)
{
	if (c->ssl) {
		SSL_free(c->ssl);
		c->ssl = NULL;
	}
	if (c->fd >= 0)
		close(c->fd);
	c->fd = -1;
	c->pos = c->len = 0;
}

static int conn_open(struct Conn *c, const struct Url *u)
{
	struct addrinfo hints, *res = NULL, *ai;
	char portstr[16];
	int rc, fd = -1;
	SSL *ssl = NULL;

	conn_close(c);
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	snprintf(portstr, sizeof(portstr), "%d", u->port);
	rc = getaddrinfo(u->host, portstr, &hints, &res);
	if (rc != 0) {
		set_media_error("cannot resolve %s: %s", u->host, gai_strerror(rc));
		log_msg("resolve %s: %s", u->host, gai_strerror(rc));
		return -1;
	}
	for (ai = res; ai; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd < 0)
			continue;
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
			break;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	if (fd < 0) {
		set_media_error("cannot connect to %s:%d: %s", u->host, u->port,
				strerror(errno));
		log_msg("connect %s:%d: %s", u->host, u->port, strerror(errno));
		return -1;
	}
	{
		struct timeval tv = { .tv_sec = HTTP_TIMEOUT_SEC, .tv_usec = 0 };
		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	}

	if (u->https) {
		SSL_CTX *ctx = tls_ctx_get();
		X509_VERIFY_PARAM *param;
		int is_ip = tls_host_is_ip(u->host);

		if (!ctx) {
			close(fd);
			return -1;
		}
		ssl = SSL_new(ctx);
		if (!ssl) {
			set_media_error("TLS setup failed for %s", u->host);
			tls_log_errors("SSL_new", u->host);
			close(fd);
			return -1;
		}
		if (!is_ip && SSL_set_tlsext_host_name(ssl, u->host) != 1) {
			set_media_error("TLS SNI setup failed for %s", u->host);
			tls_log_errors("TLS SNI", u->host);
			SSL_free(ssl);
			close(fd);
			return -1;
		}
		param = SSL_get0_param(ssl);
		X509_VERIFY_PARAM_set_hostflags(param,
					       X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
		if ((is_ip && X509_VERIFY_PARAM_set1_ip_asc(param, u->host) != 1) ||
		    (!is_ip && X509_VERIFY_PARAM_set1_host(param, u->host, 0) != 1)) {
			set_media_error("TLS host check setup failed for %s", u->host);
			tls_log_errors("TLS host check", u->host);
			SSL_free(ssl);
			close(fd);
			return -1;
		}
		if (SSL_set_fd(ssl, fd) != 1) {
			set_media_error("TLS socket setup failed for %s", u->host);
			tls_log_errors("SSL_set_fd", u->host);
			SSL_free(ssl);
			close(fd);
			return -1;
		}
		ERR_clear_error();
		rc = SSL_connect(ssl);
		if (rc != 1) {
			long vr = SSL_get_verify_result(ssl);
			if (vr != X509_V_OK) {
				const char *reason = X509_verify_cert_error_string(vr);
				if (vr == X509_V_ERR_CERT_NOT_YET_VALID ||
				    vr == X509_V_ERR_CERT_HAS_EXPIRED) {
					set_media_error("TLS certificate check failed for %s: %s (check system time)",
							u->host, reason);
				} else {
					set_media_error("TLS certificate check failed for %s: %s",
							u->host, reason);
				}
				log_msg("TLS certificate check failed for %s: %s",
					u->host, reason);
			} else {
				unsigned long e = ERR_peek_last_error();
				char emsg[256];
				if (e) {
					ERR_error_string_n(e, emsg, sizeof(emsg));
					set_media_error("TLS handshake failed for %s: %s",
							u->host, emsg);
				} else {
					set_media_error("TLS handshake failed for %s", u->host);
				}
			}
			tls_log_errors("TLS handshake", u->host);
			SSL_free(ssl);
			close(fd);
			ERR_clear_error();
			return -1;
		}
	}
	c->fd = fd;
	c->ssl = ssl;
	c->pos = c->len = 0;
	return 0;
}

static int conn_send_all(struct Conn *c, const void *buf, size_t len)
{
	const unsigned char *p = buf;

	while (len > 0) {
		size_t chunk = len > (size_t)INT_MAX ? (size_t)INT_MAX : len;
		if (c->ssl) {
			int n;
			ERR_clear_error();
			n = SSL_write(c->ssl, p, (int)chunk);
			if (n <= 0) {
				int e = SSL_get_error(c->ssl, n);
				if (e == SSL_ERROR_SYSCALL && errno == EINTR)
					continue;
				return -1;
			}
			p += n;
			len -= (size_t)n;
		} else {
			ssize_t n = send(c->fd, p, chunk, 0);
			if (n < 0) {
				if (errno == EINTR)
					continue;
				return -1;
			}
			p += n;
			len -= (size_t)n;
		}
	}
	return 0;
}

static ssize_t conn_read_some(struct Conn *c, void *buf, size_t len)
{
	if (c->ssl) {
		for (;;) {
			int n;
			if (len > (size_t)INT_MAX)
				len = (size_t)INT_MAX;
			ERR_clear_error();
			n = SSL_read(c->ssl, buf, (int)len);
			if (n > 0)
				return n;
			{
				int e = SSL_get_error(c->ssl, n);
				if (e == SSL_ERROR_ZERO_RETURN)
					return 0;
				if (e == SSL_ERROR_SYSCALL && errno == EINTR)
					continue;
				return -1;
			}
		}
	}
	{
		ssize_t n;
		do {
			n = recv(c->fd, buf, len, 0);
		} while (n < 0 && errno == EINTR);
		return n;
	}
}

static int conn_fill(struct Conn *c)
{
	ssize_t n;
	if (c->pos < c->len)
		return 0;
	n = conn_read_some(c, c->buf, sizeof(c->buf));
	if (n <= 0)
		return -1;
	c->pos = 0;
	c->len = (size_t)n;
	return 0;
}

/* Read one CRLF terminated line (without CR/LF). Returns -1 on error. */
static int conn_readline(struct Conn *c, char *line, size_t max)
{
	size_t n = 0;
	for (;;) {
		char ch;
		if (conn_fill(c) < 0)
			return -1;
		ch = (char)c->buf[c->pos++];
		if (ch == '\n') {
			if (n > 0 && line[n - 1] == '\r')
				n--;
			line[n] = '\0';
			return (int)n;
		}
		if (n + 1 >= max)
			return -1;
		line[n++] = ch;
	}
}

static int conn_readdata(struct Conn *c, void *dst, size_t len)
{
	unsigned char *out = dst;
	while (len > 0) {
		if (c->pos < c->len) {
			size_t avail = c->len - c->pos;
			size_t take = avail < len ? avail : len;
			memcpy(out, c->buf + c->pos, take);
			c->pos += take;
			out += take;
			len -= take;
			continue;
		}
		{
			ssize_t n = conn_read_some(c, out, len);
			if (n <= 0)
				return -1;
			out += n;
			len -= (size_t)n;
		}
	}
	return 0;
}

static int conn_skip(struct Conn *c, long long len)
{
	unsigned char tmp[4096];
	while (len > 0) {
		size_t take = len > (long long)sizeof(tmp) ? sizeof(tmp) : (size_t)len;
		if (conn_readdata(c, tmp, take) < 0)
			return -1;
		len -= (long long)take;
	}
	return 0;
}

struct HttpResponse {
	int status;
	long long content_length; /* -1 if absent */
	long long range_start;
	long long range_end;
	long long range_total;    /* -1 if absent or '*' */
	int keep_alive;
	int chunked;
	char location[1024];
};

static void parse_content_range(const char *v, struct HttpResponse *r)
{
	while (*v == ' ')
		v++;
	if (strncasecmp(v, "bytes", 5) != 0)
		return;
	v += 5;
	while (*v == ' ')
		v++;
	r->range_start = strtoll(v, (char **)&v, 10);
	if (*v != '-')
		return;
	v++;
	r->range_end = strtoll(v, (char **)&v, 10);
	if (*v == '/') {
		v++;
		if (*v == '*')
			r->range_total = -1;
		else
			r->range_total = strtoll(v, NULL, 10);
	}
}

static int http_send_request(struct Conn *c, const struct Url *u, int head,
			     long long off, long long end)
{
	char hosthdr[300];
	char req[2048];
	int n, is_v6 = strchr(u->host, ':') != NULL;
	int default_port = u->https ? 443 : 80;

	if (u->port == default_port) {
		if (is_v6)
			snprintf(hosthdr, sizeof(hosthdr), "[%s]", u->host);
		else
			snprintf(hosthdr, sizeof(hosthdr), "%s", u->host);
	} else {
		if (is_v6)
			snprintf(hosthdr, sizeof(hosthdr), "[%s]:%d", u->host, u->port);
		else
			snprintf(hosthdr, sizeof(hosthdr), "%s:%d", u->host, u->port);
	}
	if (head) {
		n = snprintf(req, sizeof(req),
			     "HEAD %s HTTP/1.1\r\n"
			     "Host: %s\r\n"
			     "User-Agent: msd_http/1.0\r\n"
			     "Accept-Encoding: identity\r\n"
			     "Connection: keep-alive\r\n\r\n",
			     u->path, hosthdr);
	} else {
		n = snprintf(req, sizeof(req),
			     "GET %s HTTP/1.1\r\n"
			     "Host: %s\r\n"
			     "User-Agent: msd_http/1.0\r\n"
			     "Accept-Encoding: identity\r\n"
			     "Range: bytes=%lld-%lld\r\n"
			     "Connection: keep-alive\r\n\r\n",
			     u->path, hosthdr, off, end);
	}
	if (n <= 0 || (size_t)n >= sizeof(req))
		return -1;
	return conn_send_all(c, req, (size_t)n);
}

static int http_read_response(struct Conn *c, struct HttpResponse *r)
{
	char line[2048];
	int code;

	memset(r, 0, sizeof(*r));
	r->content_length = -1;
	r->range_start = r->range_end = r->range_total = -1;
	r->keep_alive = 1;

	if (conn_readline(c, line, sizeof(line)) < 0)
		return -1;
	if (sscanf(line, "HTTP/%*d.%*d %d", &code) != 1)
		return -1;
	r->status = code;

	for (;;) {
		char *colon, *name, *val, *p;
		if (conn_readline(c, line, sizeof(line)) < 0)
			return -1;
		if (line[0] == '\0')
			break;
		colon = strchr(line, ':');
		if (!colon)
			continue;
		*colon = '\0';
		name = line;
		val = colon + 1;
		while (*val == ' ' || *val == '\t')
			val++;
		p = val + strlen(val);
		while (p > val && (p[-1] == ' ' || p[-1] == '\t'))
			*--p = '\0';

		if (strcasecmp(name, "Content-Length") == 0) {
			r->content_length = strtoll(val, NULL, 10);
		} else if (strcasecmp(name, "Content-Range") == 0) {
			parse_content_range(val, r);
		} else if (strcasecmp(name, "Location") == 0) {
			snprintf(r->location, sizeof(r->location), "%s", val);
		} else if (strcasecmp(name, "Transfer-Encoding") == 0) {
			if (strcasestr(val, "chunked"))
				r->chunked = 1;
		} else if (strcasecmp(name, "Connection") == 0) {
			if (strcasestr(val, "close"))
				r->keep_alive = 0;
		}
	}
	return 0;
}

/* Handle a Location header: absolute, root-relative or path-relative. */
static int url_apply_redirect(struct Url *u, const char *loc)
{
	if (strncasecmp(loc, "http://", 7) == 0 ||
	    strncasecmp(loc, "https://", 8) == 0)
		return parse_url(loc, u);
	if (loc[0] == '/' && loc[1] == '/') {
		char abs[2048];
		int n = snprintf(abs, sizeof(abs), "%s:%s",
				 u->https ? "https" : "http", loc);
		if (n <= 0 || (size_t)n >= sizeof(abs))
			return -1;
		return parse_url(abs, u);
	}
	if (loc[0] == '/') {
		if (strlen(loc) >= sizeof(u->path))
			return -1;
		strcpy(u->path, loc);
		return 0;
	}
	/* relative to the directory of the current path */
	{
		char dir[1024], joined[2048];
		const char *slash = strrchr(u->path, '/');
		size_t dlen = slash ? (size_t)(slash - u->path + 1) : 1;
		if (dlen >= sizeof(dir))
			return -1;
		if (dlen == 1) {
			dir[0] = '/';
			dir[1] = '\0';
		} else {
			memcpy(dir, u->path, dlen);
			dir[dlen] = '\0';
		}
		snprintf(joined, sizeof(joined), "%s%s", dir, loc);
		if (strlen(joined) >= sizeof(u->path))
			return -1;
		strcpy(u->path, joined);
		return 0;
	}
}

/*
 * Fetch [off, off+len) from the URL into buf.
 * Returns 0 on success, -1 on error. Retries once on connection loss.
 */
static int http_fetch_range(struct Url *u, struct Conn *c, long long off,
			    size_t len, void *buf)
{
	int attempt, redirects;

	for (attempt = 0; attempt < 3; attempt++) {
		int retry = 0;

		for (redirects = 0; redirects < 6; redirects++) {
			struct HttpResponse r;
			long long end = off + (long long)len - 1;

			if (c->fd < 0 && conn_open(c, u) < 0)
				break;
			if (http_send_request(c, u, 0, off, end) < 0) {
				conn_close(c);
				retry = 1;
				break;
			}
			if (http_read_response(c, &r) < 0) {
				conn_close(c);
				retry = 1;
				break;
			}

			if ((r.status == 301 || r.status == 302 || r.status == 303 ||
			     r.status == 307 || r.status == 308) &&
			    r.location[0]) {
				conn_close(c);
				if (url_apply_redirect(u, r.location) < 0) {
					log_msg("bad redirect location: %s", r.location);
					return -1;
				}
				continue;
			}

			if (r.chunked) {
				log_msg("server sent chunked encoding for range request");
				conn_close(c);
				return -1;
			}

			if (r.status == 206) {
				if (r.range_start >= 0 && r.range_start != off) {
					log_msg("server returned wrong range (%lld, wanted %lld)",
						r.range_start, off);
					conn_close(c);
					return -1;
				}
				if (r.content_length >= 0 &&
				    (unsigned long long)r.content_length < len) {
					log_msg("short range response (%lld < %zu)",
						r.content_length, len);
					conn_close(c);
					return -1;
				}
				if (conn_readdata(c, buf, len) < 0) {
					conn_close(c);
					retry = 1;
					break;
				}
				if ((r.content_length >= 0 &&
				     (unsigned long long)r.content_length != len) ||
				    !r.keep_alive)
					conn_close(c);
				return 0;
			}

			if (r.status == 200) {
				/* Server ignored the Range header. */
				if (off > 0 && conn_skip(c, off) < 0) {
					conn_close(c);
					retry = 1;
					break;
				}
				if (conn_readdata(c, buf, len) < 0) {
					conn_close(c);
					retry = 1;
					break;
				}
				/* Remaining body is unread: drop the connection. */
				conn_close(c);
				return 0;
			}

			if (r.status == 416) {
				log_msg("HTTP 416 range not satisfiable at %lld+%zu",
					off, len);
				conn_close(c);
				return -1;
			}
			log_msg("HTTP error %d for %s%s", r.status, u->host, u->path);
			conn_close(c);
			if (r.status >= 500 && attempt + 1 < 3) {
				retry = 1;
				sleep(1);
			} else {
				return -1;
			}
			break;
		}
		if (!retry)
			return -1;
		if (attempt + 1 < 3)
			sleep(1);
	}
	return -1;
}

/*
 * Send a HEAD or GET request and follow redirects.
 * Returns 0 with the final response in *r, -1 on transport error, or -2 on a
 * bad or looping redirect.
 */
static int http_probe_request(struct Url *u, struct Conn *c, int head,
			      struct HttpResponse *r)
{
	int redirects;

	for (redirects = 0; redirects <= 6; redirects++) {
		if (conn_open(c, u) < 0)
			return -1;
		if (http_send_request(c, u, head, 0, 0) < 0) {
			conn_close(c);
			return -1;
		}
		if (http_read_response(c, r) < 0) {
			conn_close(c);
			return -1;
		}
		if ((r->status == 301 || r->status == 302 || r->status == 303 ||
		     r->status == 307 || r->status == 308) && r->location[0]) {
			conn_close(c);
			if (url_apply_redirect(u, r->location) < 0) {
				log_msg("bad redirect location: %s", r->location);
				set_media_error("bad redirect location from %s", u->host);
				return -2;
			}
			continue;
		}
		return 0;
	}
	conn_close(c);
	log_msg("too many redirects for %s%s", u->host, u->path);
	set_media_error("too many redirects for %s", u->host);
	return -2;
}

static int http_probe_size(struct Url *u, struct Conn *c, long long *size)
{
	struct HttpResponse r;
	int rc;

	g_media_error[0] = '\0';
	conn_close(c);
	rc = http_probe_request(u, c, 1, &r);
	if (rc == 0) {
		if (r.status == 200 && r.content_length > 0) {
			*size = r.content_length;
			conn_close(c);
			return 0;
		}
		if (r.status == 206 && r.range_total > 0) {
			*size = r.range_total;
			conn_close(c);
			return 0;
		}
	}
	if (rc == -2)
		return -1;
	/* HEAD not usable: try a 1-byte range GET. */
	conn_close(c);
	rc = http_probe_request(u, c, 0, &r);
	if (rc == -2)
		return -1;
	if (rc < 0) {
		if (!g_media_error[0])
			set_media_error("HTTP GET request failed for %s", u->host);
		conn_close(c);
		return -1;
	}
	if (r.status == 206 && r.range_total > 0) {
		*size = r.range_total;
		conn_close(c);
		return 0;
	}
	if (r.status == 200 && r.content_length > 0) {
		*size = r.content_length;
		conn_close(c);
		return 0;
	}
	set_media_error("media server returned HTTP %d", r.status);
	log_msg("cannot determine media size (HTTP %d)", r.status);
	conn_close(c);
	return -1;
}

/* ------------------------------------------------------------------ */
/* Block cache backed by HTTP range requests                          */
/* ------------------------------------------------------------------ */

struct CacheSlot {
	unsigned char *data;
	long long block; /* -1 = empty */
	unsigned long stamp;
};

struct Media {
	struct Url url;
	struct Conn conn;
	int local_fd;
	long long size;
	size_t chunk; /* bytes per cached block */
	int slots;
	struct CacheSlot *cache;
	unsigned long clock;
};

static void media_free(struct Media *m)
{
	int i;
	if (m->local_fd >= 0) {
		close(m->local_fd);
		m->local_fd = -1;
	}
	if (m->cache) {
		for (i = 0; i < m->slots; i++)
			free(m->cache[i].data);
		free(m->cache);
		m->cache = NULL;
	}
	conn_close(&m->conn);
}

static int media_init(struct Media *m, const char *url, size_t chunk_kb,
		      size_t cache_kb)
{
	long long size;
	int i;

	memset(m, 0, sizeof(*m));
	m->local_fd = -1;
	conn_init(&m->conn);
	if (parse_url(url, &m->url) < 0) {
		if (!g_media_error[0])
			set_media_error("invalid URL (see log)");
		return -1;
	}
	if (chunk_kb == 0)
		chunk_kb = 64;
	m->chunk = chunk_kb * 1024;
	m->slots = (int)((cache_kb * 1024) / m->chunk);
	if (m->slots < 2)
		m->slots = 2;

	if (m->url.local) {
		struct stat st;
		int fd = open(m->url.path, O_RDONLY);
		if (fd < 0) {
			log_msg("cannot open local file %s: %s",
				m->url.path, strerror(errno));
			set_media_error("cannot open file %s: %s",
					m->url.path, strerror(errno));
			return -1;
		}
		if (fstat(fd, &st) < 0) {
			log_msg("cannot stat local file %s: %s",
				m->url.path, strerror(errno));
			set_media_error("cannot stat file %s: %s",
					m->url.path, strerror(errno));
			close(fd);
			return -1;
		}
		if (!S_ISREG(st.st_mode)) {
			log_msg("local path is not a regular file: %s",
				m->url.path);
			set_media_error("not a regular file: %s", m->url.path);
			close(fd);
			return -1;
		}
		if (st.st_size <= 0) {
			log_msg("local file is empty: %s", m->url.path);
			set_media_error("local file is empty: %s", m->url.path);
			close(fd);
			return -1;
		}
		m->local_fd = fd;
		m->size = (long long)st.st_size;
		return 0;
	}

	if (http_probe_size(&m->url, &m->conn, &size) < 0)
		return -1;
	if (size <= 0) {
		log_msg("media size is zero");
		return -1;
	}
	m->size = size;
	m->cache = calloc((size_t)m->slots, sizeof(*m->cache));
	if (!m->cache) {
		log_msg("out of memory for cache");
		return -1;
	}
	for (i = 0; i < m->slots; i++) {
		m->cache[i].data = malloc(m->chunk);
		m->cache[i].block = -1;
		if (!m->cache[i].data) {
			log_msg("out of memory for cache block");
			media_free(m);
			return -1;
		}
	}
	return 0;
}

static struct CacheSlot *cache_find(struct Media *m, long long block)
{
	int i;
	struct CacheSlot *victim = &m->cache[0];

	for (i = 0; i < m->slots; i++) {
		if (m->cache[i].block == block) {
			m->cache[i].stamp = ++m->clock;
			return &m->cache[i];
		}
		if (m->cache[i].block < 0)
			victim = &m->cache[i];
		else if (victim->block >= 0 &&
			 m->cache[i].stamp < victim->stamp)
			victim = &m->cache[i];
	}
	return victim;
}

static int media_read_block(struct Media *m, long long block,
			    unsigned char *out, size_t *out_len)
{
	long long start = block * (long long)m->chunk;
	size_t len;
	int tries;

	if (start >= m->size)
		return -1;
	len = m->chunk;
	if (start + (long long)len > m->size)
		len = (size_t)(m->size - start);

	for (tries = 0; tries < 3; tries++) {
		if (http_fetch_range(&m->url, &m->conn, start, len, out) == 0) {
			*out_len = len;
			return 0;
		}
		if (g_stop)
			break;
		sleep(1);
	}
	return -1;
}

static int media_read(struct Media *m, long long off, unsigned char *buf,
		      size_t len)
{
	if (m->local_fd >= 0) {
		if (off < 0 || off > m->size ||
		    (unsigned long long)len > (unsigned long long)(m->size - off))
			return -1;
		while (len > 0) {
			ssize_t n = pread(m->local_fd, buf, len, (off_t)off);
			if (n < 0) {
				if (errno == EINTR)
					continue;
				return -1;
			}
			if (n == 0)
				return -1;
			buf += n;
			off += n;
			len -= (size_t)n;
		}
		return 0;
	}
	while (len > 0) {
		long long block = off / (long long)m->chunk;
		size_t intrab = (size_t)(off % (long long)m->chunk);
		struct CacheSlot *slot;
		size_t block_len, take;

		if (off < 0 || off >= m->size)
			return -1;
		slot = cache_find(m, block);
		if (slot->block != block) {
			size_t got = 0;
			if (media_read_block(m, block, slot->data, &got) < 0) {
				slot->block = -1;
				return -1;
			}
			slot->block = block;
			slot->stamp = ++m->clock;
		}
		block_len = m->chunk;
		if (block * (long long)m->chunk + (long long)block_len > m->size)
			block_len = (size_t)(m->size - block * (long long)m->chunk);
		if (intrab >= block_len)
			return -1;
		take = block_len - intrab;
		if (take > len)
			take = len;
		memcpy(buf, slot->data + intrab, take);
		off += (long long)take;
		buf += take;
		len -= take;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* NBD server loop                                                    */
/* ------------------------------------------------------------------ */

static uint32_t get_be32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t get_be64(const unsigned char *p)
{
	return ((uint64_t)get_be32(p) << 32) | (uint64_t)get_be32(p + 4);
}

static void put_be32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

static int read_full(int fd, void *buf, size_t len)
{
	unsigned char *p = buf;
	while (len > 0) {
		ssize_t n = read(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int drain_socket(int fd, size_t len)
{
	unsigned char tmp[4096];
	while (len > 0) {
		size_t take = len > sizeof(tmp) ? sizeof(tmp) : len;
		if (read_full(fd, tmp, take) < 0)
			return -1;
		len -= take;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;
	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int nbd_send_reply(int fd, const unsigned char handle[8], uint32_t err,
			  const void *data, size_t len)
{
	unsigned char hdr[16];
	put_be32(hdr, NBD_REP_MAGIC);
	put_be32(hdr + 4, err);
	memcpy(hdr + 8, handle, 8);
	if (write_full(fd, hdr, sizeof(hdr)) < 0)
		return -1;
	if (err == 0 && data && len > 0) {
		if (write_full(fd, data, len) < 0)
			return -1;
	}
	return 0;
}

struct ServerWorker {
	int sock;
	struct Media *media;
};

static int nbd_serve(struct ServerWorker *s)
{
	unsigned char req[28];
	unsigned char *data = NULL;
	size_t cap = 0;

	for (;;) {
		uint32_t magic, type, len;
		uint64_t from;
		uint32_t err = 0;
		unsigned char handle[8];

		if (read_full(s->sock, req, sizeof(req)) < 0)
			break;
		magic = get_be32(req);
		if (magic != NBD_REQ_MAGIC) {
			log_msg("bad NBD request magic 0x%08x", magic);
			break;
		}
		type = get_be32(req + 4);
		memcpy(handle, req + 8, 8);
		from = get_be64(req + 16);
		len = get_be32(req + 24);

		if (type == NBD_CMD_DISC)
			break;

		if (type == NBD_CMD_READ) {
			if (len > MAX_NBD_REQ_LEN ||
			    from > (uint64_t)s->media->size ||
			    (uint64_t)len > (uint64_t)s->media->size - from) {
				log_msg("NBD read out of range: start=%llu len=%u",
					(unsigned long long)from, len);
				err = EIO;
			} else {
				if (len > cap) {
					unsigned char *nd = realloc(data, len ? len : 1);
					if (!nd) {
						err = ENOMEM;
					} else {
						data = nd;
						cap = len;
					}
				}
				if (!err &&
				    media_read(s->media, (long long)from, data, len) < 0) {
					log_msg("read failed at %llu+%u",
						(unsigned long long)from, len);
					err = EIO;
				}
			}
			if (nbd_send_reply(s->sock, handle, err,
					   err ? NULL : data, len) < 0)
				break;
		} else if (type == NBD_CMD_WRITE) {
			if (len > 0 && drain_socket(s->sock, len) < 0)
				break;
			nbd_send_reply(s->sock, handle, EROFS, NULL, 0);
		} else if (type == NBD_CMD_FLUSH) {
			nbd_send_reply(s->sock, handle, 0, NULL, 0);
		} else if (type == NBD_CMD_TRIM) {
			nbd_send_reply(s->sock, handle, 0, NULL, 0);
		} else {
			log_msg("unknown NBD command %u", type);
			nbd_send_reply(s->sock, handle, EINVAL, NULL, 0);
		}
	}
	free(data);
	return 0;
}

/* ------------------------------------------------------------------ */
/* USB gadget via configfs                                            */
/* ------------------------------------------------------------------ */

struct Gadget {
	char name[64];
	char base[256];
	char udc[256];
};

static char g_gadget_err[512];

static void set_gadget_err(const char *what, const char *path, int err)
{
	snprintf(g_gadget_err, sizeof(g_gadget_err), "%s %s: %s",
		 what, path, strerror(err));
	log_msg("%s", g_gadget_err);
}

static int write_file_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;
	size_t len = strlen(val);
	int e;

	if (fd < 0) {
		e = errno;
		set_gadget_err("open", path, e);
		errno = e;
		return -1;
	}
	n = write(fd, val, len);
	if (n < 0 || (size_t)n != len) {
		e = (n < 0) ? errno : EIO;
		close(fd);
		set_gadget_err("write", path, e);
		errno = e;
		return -1;
	}
	close(fd);
	return 0;
}

/* Detach a gadget from its UDC. Configfs needs "none" (or a
 * newline); a zero-byte write does nothing. */
static int gadget_unbind_path(const char *udc_path)
{
	char cur[64];
	int fd = open(udc_path, O_RDONLY);
	ssize_t n;
	int wfd;

	if (fd >= 0) {
		n = read(fd, cur, sizeof(cur) - 1);
		close(fd);
		if (n <= 0)
			return 0;
		cur[n] = '\0';
		if (cur[0] == '\0' || cur[0] == '\n')
			return 0;
	}
	wfd = open(udc_path, O_WRONLY);
	if (wfd < 0)
		return -1;
	if (write(wfd, "none", 4) < 0) {
		int e = errno;
		close(wfd);
		log_msg("unbind %s: %s", udc_path, strerror(e));
		return -1;
	}
	close(wfd);
	return 0;
}

static int make_dir(const char *path)
{
	if (mkdir(path, 0755) == 0 || errno == EEXIST)
		return 0;
	set_gadget_err("mkdir", path, errno);
	return -1;
}

static int find_udc(char *out, size_t n)
{
	DIR *d = opendir("/sys/class/udc");
	struct dirent *de;

	if (!d) {
		set_gadget_err("open", "/sys/class/udc", errno);
		return -1;
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		snprintf(out, n, "%s", de->d_name);
		closedir(d);
		return 0;
	}
	closedir(d);
	set_gadget_err("find UDC", "/sys/class/udc", ENOENT);
	return -1;
}

static int ensure_configfs(void);

static void gadget_path(struct Gadget *g, char *out, size_t n,
			const char *fmt, ...)
{
	char sub[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(sub, sizeof(sub), fmt, ap);
	va_end(ap);
	snprintf(out, n, "%s/%s", g->base, sub);
}

static void gadget_cleanup(struct Gadget *g)
{
	char p[PATH_MAX];

	/* Eject the LUN before unbinding the UDC.  Otherwise the
	 * file-storage thread can still be doing I/O on /dev/nbd0 and
	 * race the DWC3 endpoint teardown, which crashes the RV1106
	 * kernel in __dwc3_gadget_ep_set_halt. */
	gadget_path(g, p, sizeof(p), "functions/mass_storage.0/lun.0/file");
	if (access(p, F_OK) == 0) {
		if (write_file_str(p, "\n") < 0)
			log_msg("failed to eject LUN before unbind");
	}

	gadget_path(g, p, sizeof(p), "UDC");
	if (access(p, F_OK) == 0)
		gadget_unbind_path(p);

	gadget_path(g, p, sizeof(p), "configs/c.1/mass_storage.0");
	unlink(p);
	gadget_path(g, p, sizeof(p), "configs/c.1/strings/0x409");
	rmdir(p);
	gadget_path(g, p, sizeof(p), "configs/c.1");
	rmdir(p);
	gadget_path(g, p, sizeof(p), "functions/mass_storage.0");
	rmdir(p);
	gadget_path(g, p, sizeof(p), "strings/0x409");
	rmdir(p);
	rmdir(g->base);
}

static int ensure_configfs(void)
{
	struct stat st;

	if (stat("/sys/kernel/config/usb_gadget", &st) == 0)
		return 0;
	if (mkdir("/sys/kernel/config", 0755) < 0 && errno != EEXIST) {
		set_gadget_err("mkdir", "/sys/kernel/config", errno);
		return -1;
	}
	if (mount("none", "/sys/kernel/config", "configfs", 0, NULL) < 0 &&
	    errno != EBUSY) {
		set_gadget_err("mount configfs", "/sys/kernel/config", errno);
		return -1;
	}
	if (stat("/sys/kernel/config/usb_gadget", &st) < 0) {
		set_gadget_err("find usb_gadget in", "/sys/kernel/config", errno);
		return -1;
	}
	return 0;
}

/* Unbind every gadget except keep_name from the UDC. The default
 * Rockchip gadget uses RNDIS, so it must be detached before the
 * CD-ROM gadget can bind. */
static void gadget_unbind_others(const char *keep_name)
{
	DIR *d = opendir("/sys/kernel/config/usb_gadget");
	struct dirent *de;
	char p[PATH_MAX];

	if (!d)
		return;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (keep_name && strcmp(de->d_name, keep_name) == 0)
			continue;
		snprintf(p, sizeof(p), "/sys/kernel/config/usb_gadget/%s/UDC",
			 de->d_name);
		if (access(p, F_OK) == 0) {
			log_msg("unbinding existing USB gadget %s", de->d_name);
			gadget_unbind_path(p);
		}
	}
	closedir(d);
}

static int gadget_setup(struct Gadget *g, const char *name,
			const char *nbd_dev, int disk)
{
	char p[PATH_MAX];
	char saved[512];

	g_gadget_err[0] = '\0';
	if (ensure_configfs() < 0)
		return -1;
	snprintf(g->name, sizeof(g->name), "%s", name);
	snprintf(g->base, sizeof(g->base), "/sys/kernel/config/usb_gadget/%s",
		 name);
	gadget_unbind_others(name);
	gadget_cleanup(g);

	if (find_udc(g->udc, sizeof(g->udc)) < 0)
		return -1;
	log_msg("using UDC %s, gadget %s", g->udc, name);
	if (make_dir(g->base) < 0)
		return -1;

	gadget_path(g, p, sizeof(p), "idVendor");
	if (write_file_str(p, "0x1d6b") < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "idProduct");
	if (write_file_str(p, "0x0104") < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "bcdUSB");
	if (write_file_str(p, "0x0200") < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "bcdDevice");
	if (write_file_str(p, "0x0100") < 0)
		goto fail;

	gadget_path(g, p, sizeof(p), "strings/0x409");
	if (make_dir(p) < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "strings/0x409/serialnumber");
	if (write_file_str(p, "luckfox001") < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "strings/0x409/manufacturer");
	if (write_file_str(p, "DiskEmu") < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "strings/0x409/product");
	if (write_file_str(p, disk ? "Net USB Disk" : "Net CD-ROM") < 0)
		goto fail;

	gadget_path(g, p, sizeof(p), "configs/c.1");
	if (make_dir(p) < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "configs/c.1/strings/0x409");
	if (make_dir(p) < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "configs/c.1/strings/0x409/configuration");
	if (write_file_str(p, disk ? "Net USB Disk" : "Net CD-ROM") < 0)
		goto fail;

	gadget_path(g, p, sizeof(p), "functions/mass_storage.0");
	if (make_dir(p) < 0)
		goto fail;
	/* Do not halt the bulk endpoints.  On the RV1106 DWC3 a halt
	 * racing disconnect can dereference a NULL dwc3 pointer.  The
	 * function reports errors with a zero-length packet instead. */
	gadget_path(g, p, sizeof(p), "functions/mass_storage.0/stall");
	if (write_file_str(p, "0") < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "functions/mass_storage.0/lun.0/cdrom");
	if (write_file_str(p, disk ? "0" : "1") < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "functions/mass_storage.0/lun.0/ro");
	if (write_file_str(p, "1") < 0)
		goto fail;
	gadget_path(g, p, sizeof(p), "functions/mass_storage.0/lun.0/removable");
	if (write_file_str(p, disk ? "0" : "1") < 0)
		goto fail;
	/* SCSI INQUIRY: 8 byte vendor, 16 byte product, 4 byte revision. */
	{
		char inquiry[32];
		snprintf(inquiry, sizeof(inquiry), "%-8s%-16s%-4s",
			 "DiskEmu", disk ? "Net USB Disk" : "Net CD-ROM",
			 "0100");
		gadget_path(g, p, sizeof(p),
			    "functions/mass_storage.0/lun.0/inquiry_string");
		if (write_file_str(p, inquiry) < 0)
			goto fail;
	}
	gadget_path(g, p, sizeof(p), "functions/mass_storage.0/lun.0/file");
	if (write_file_str(p, nbd_dev) < 0)
		goto fail;

	{
		char link[PATH_MAX];
		char target[PATH_MAX];
		gadget_path(g, link, sizeof(link), "configs/c.1/mass_storage.0");
		gadget_path(g, target, sizeof(target),
			    "functions/mass_storage.0");
		/* configfs resolves the target from the current directory,
		 * so give it an absolute path. */
		if (symlink(target, link) < 0 && errno != EEXIST) {
			set_gadget_err("symlink", link, errno);
			goto fail;
		}
	}

	gadget_path(g, p, sizeof(p), "UDC");
	if (write_file_str(p, g->udc) < 0)
		goto fail;
	return 0;

fail:
	snprintf(saved, sizeof(saved), "%s", g_gadget_err);
	gadget_cleanup(g);
	snprintf(g_gadget_err, sizeof(g_gadget_err), "%s", saved);
	return -1;
}

static void gadget_teardown(struct Gadget *g)
{
	gadget_cleanup(g);
}

/* ------------------------------------------------------------------ */
/* NBD device setup and worker threads                                */
/* ------------------------------------------------------------------ */

struct NbdWorker {
	int fd; /* /dev/nbdX */
	int do_it_rc;
};

static void *nbd_do_it_thread(void *arg)
{
	struct NbdWorker *w = arg;
	w->do_it_rc = ioctl(w->fd, NBD_DO_IT);
	return NULL;
}

static void *server_thread(void *arg)
{
	struct ServerWorker *w = arg;
	nbd_serve(w);
	return NULL;
}

static int wait_nbd_size(const char *dev, long long expected_sectors)
{
	const char *base = strrchr(dev, '/');
	char path[256];
	int i;

	base = base ? base + 1 : dev;
	snprintf(path, sizeof(path), "/sys/block/%s/size", base);
	for (i = 0; i < 100; i++) {
		FILE *f = fopen(path, "r");
		if (f) {
			long long v = 0;
			if (fscanf(f, "%lld", &v) == 1) {
				fclose(f);
				if (v == expected_sectors)
					return 0;
			} else {
				fclose(f);
			}
		}
		usleep(50 * 1000);
	}
	log_msg("NBD device size did not appear in time");
	return -1;
}

/* ------------------------------------------------------------------ */
/* Main                                                               */
/* ------------------------------------------------------------------ */

#define MODE_SERVE 0
#define MODE_WEB 1

struct Options {
	int mode;
	const char *url;
	const char *dev;
	const char *name;
	const char *pidfile;
	const char *logfile;
	size_t chunk_kb;
	size_t cache_kb;
	int port;
	int daemonize;
	int probe_timeout;
	int disk;
	struct MsdConfig config;
};

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s serve <url> [options]        serve one http://, https://, or file:// URL (no web server)\n"
		"  %s web [options]                run the control web server\n"
		"Options:\n"
		"  --dev <path>          NBD device to use (default /dev/nbd0)\n"
		"  --name <name>         USB gadget configfs name (default msd)\n"
		"  --chunk-kb <n>        HTTP(S) range fetch / cache block size (default 64)\n"
		"  --cache-kb <n>        Total cache size in KB (default 4096)\n"
		"  --port <n>            Control web server port (default 8080, web mode)\n"
		"  --pidfile <path>      Write daemon PID here (default /var/run/msd_http.pid)\n"
		"  --logfile <path>      Log file when running as daemon\n"
		"  --connect-timeout <s> Seconds to retry URL probe at startup (default 30)\n"
		"  --disk                Expose media as a read-only USB disk (default CD-ROM)\n"
		"  -d, --daemon          Run in the background\n"
		"  -h, --help            Show this help\n",
		prog, prog);
}

static int parse_options(int argc, char **argv, struct Options *o)
{
	int i;
	memset(o, 0, sizeof(*o));
	o->dev = "/dev/nbd0";
	o->name = "msd";
	o->pidfile = "/var/run/msd_http.pid";
	o->chunk_kb = 64;
	o->cache_kb = 4096;
	o->port = 8080;
	o->probe_timeout = 30;

	if (argc < 2) {
		usage(argv[0]);
		return -1;
	}
	if (strcmp(argv[1], "serve") == 0) {
		if (argc < 3) {
			usage(argv[0]);
			return -1;
		}
		o->mode = MODE_SERVE;
		o->url = argv[2];
		i = 3;
	} else if (strcmp(argv[1], "web") == 0 ||
		   strcmp(argv[1], "daemon") == 0) {
		o->mode = MODE_WEB;
		i = 2;
	} else {
		usage(argv[0]);
		return -1;
	}

	for (; i < argc; i++) {
		const char *a = argv[i];
		if (strcmp(a, "-d") == 0 || strcmp(a, "--daemon") == 0) {
			o->daemonize = 1;
		} else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			usage(argv[0]);
			exit(0);
		} else if (strcmp(a, "--dev") == 0 && i + 1 < argc) {
			o->dev = argv[++i];
		} else if (strcmp(a, "--name") == 0 && i + 1 < argc) {
			o->name = argv[++i];
		} else if (strcmp(a, "--pidfile") == 0 && i + 1 < argc) {
			o->pidfile = argv[++i];
		} else if (strcmp(a, "--logfile") == 0 && i + 1 < argc) {
			o->logfile = argv[++i];
		} else if (strcmp(a, "--chunk-kb") == 0 && i + 1 < argc) {
			o->chunk_kb = (size_t)strtoul(argv[++i], NULL, 10);
		} else if (strcmp(a, "--cache-kb") == 0 && i + 1 < argc) {
			o->cache_kb = (size_t)strtoul(argv[++i], NULL, 10);
		} else if (strcmp(a, "--port") == 0 && i + 1 < argc) {
			o->port = atoi(argv[++i]);
		} else if (strcmp(a, "--connect-timeout") == 0 && i + 1 < argc) {
			o->probe_timeout = atoi(argv[++i]);
		} else if (strcmp(a, "--disk") == 0) {
			o->disk = 1;
		} else {
			log_msg("unknown option: %s", a);
			usage(argv[0]);
			return -1;
		}
	}
	if (o->mode == MODE_SERVE && (!o->url || !o->url[0])) {
		log_msg("URL is empty");
		return -1;
	}
	if (o->port <= 0 || o->port > 65535) {
		log_msg("bad port: %d", o->port);
		return -1;
	}
	return 0;
}

static void load_saved_options(struct Options *o)
{
	char *buf;
	size_t len;

	msd_config_init(&o->config);
	buf = malloc(CONFIG_STORE_MAX_PAYLOAD + 1);
	if (!buf) {
		log_msg("out of memory for configuration buffer");
		return;
	}
	if (config_store_load(buf, CONFIG_STORE_MAX_PAYLOAD, &len) < 0) {
		free(buf);
		return;
	}
	buf[len] = '\0';
	if (msd_config_from_json(&o->config, buf, len) < 0)
		log_msg("ignoring invalid saved configuration");
	free(buf);
}

static int probe_with_retry(struct Media *m, const char *url,
			    size_t chunk_kb, size_t cache_kb, int timeout_sec)
{
	int waited = 0;
	int first = 1;

	if (strncasecmp(url, "file://", 7) == 0)
		return media_init(m, url, chunk_kb, cache_kb);

	for (;;) {
		if (media_init(m, url, chunk_kb, cache_kb) == 0)
			return 0;
		if (g_stop)
			return -1;
		if (waited >= timeout_sec) {
			log_msg("failed to open media URL after %d s", waited);
			return -1;
		}
		if (first) {
			log_msg("waiting for network/media (URL %s)...", url);
			first = 0;
		}
		sleep(2);
		waited += 2;
	}
}

static void write_pidfile(const char *path)
{
	FILE *f;
	if (!path || !path[0])
		return;
	f = fopen(path, "w");
	if (!f) {
		log_msg("cannot write pidfile %s: %s", path, strerror(errno));
		return;
	}
	fprintf(f, "%d\n", (int)getpid());
	fclose(f);
}

static void daemonize(const char *logfile)
{
	int fd;
	pid_t pid = fork();
	if (pid < 0) {
		log_msg("fork: %s", strerror(errno));
		exit(1);
	}
	if (pid > 0)
		_exit(0);
	setsid();
	chdir("/");
	fd = open("/dev/null", O_RDWR);
	if (fd >= 0) {
		dup2(fd, 0);
		if (fd > 2)
			close(fd);
	}
	if (logfile && logfile[0]) {
		fd = open(logfile, O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (fd >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2)
				close(fd);
		} else {
			fd = open("/dev/null", O_WRONLY);
			if (fd >= 0) {
				dup2(fd, 1);
				dup2(fd, 2);
				if (fd > 2)
					close(fd);
			}
		}
	}
}

/* ------------------------------------------------------------------ */
/* Media session (NBD + USB gadget)                                   */
/* ------------------------------------------------------------------ */

struct Session {
	struct Media media;
	struct Gadget gadget;
	struct NbdWorker nbd_worker;
	struct ServerWorker srv_worker;
	pthread_t th_do_it;
	pthread_t th_server;
	int sp[2];
	int nbd_fd;
	int do_it_started;
	int server_started;
	int running;
	int disk;
	long long size;
	char url[2048];
};

static char g_last_error[512];

static void set_error(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_last_error, sizeof(g_last_error), fmt, ap);
	va_end(ap);
	log_msg("%s", g_last_error);
}

static void session_reset(struct Session *s)
{
	memset(s, 0, sizeof(*s));
	s->sp[0] = s->sp[1] = -1;
	s->nbd_fd = -1;
	s->media.local_fd = -1;
	conn_init(&s->media.conn);
}

static void session_stop(struct Session *s)
{
	if (s->gadget.name[0]) {
		gadget_teardown(&s->gadget);
		s->gadget.name[0] = '\0';
	}
	if (s->nbd_fd >= 0 && s->do_it_started)
		ioctl(s->nbd_fd, NBD_DISCONNECT);
	if (s->sp[1] >= 0)
		shutdown(s->sp[1], SHUT_RDWR);
	if (s->server_started) {
		pthread_join(s->th_server, NULL);
		s->server_started = 0;
	}
	if (s->do_it_started) {
		pthread_join(s->th_do_it, NULL);
		s->do_it_started = 0;
	}
	if (s->nbd_fd >= 0)
		ioctl(s->nbd_fd, NBD_CLEAR_SOCK);
	if (s->sp[0] >= 0)
		close(s->sp[0]);
	if (s->sp[1] >= 0)
		close(s->sp[1]);
	if (s->nbd_fd >= 0)
		close(s->nbd_fd);
	media_free(&s->media);
	if (s->running)
		log_msg("media %s unmounted", s->url);
	session_reset(s);
}

static int session_start(struct Session *s, const char *url,
			 const struct Options *o, int retry_timeout, int disk)
{
	long long size_rounded, sectors;

	if (s->running) {
		set_error("a media is already mounted");
		return -1;
	}
	session_reset(s);
	s->disk = disk ? 1 : 0;
	if (!url || !url[0]) {
		set_error("URL is empty");
		return -1;
	}
	if (strlen(url) >= sizeof(s->url)) {
		set_error("URL is too long");
		return -1;
	}

	g_media_error[0] = '\0';
	if (retry_timeout > 0) {
		if (probe_with_retry(&s->media, url, o->chunk_kb, o->cache_kb,
				     retry_timeout) < 0) {
			if (g_media_error[0])
				set_error("cannot open media URL: %s: %s", url,
					  g_media_error);
			else
				set_error("cannot open media URL: %s", url);
			goto fail;
		}
	} else if (media_init(&s->media, url, o->chunk_kb, o->cache_kb) < 0) {
		if (g_media_error[0])
			set_error("cannot open media URL: %s: %s", url,
				  g_media_error);
		else
			set_error("cannot open media URL: %s", url);
		goto fail;
	}
	log_msg("media %s size %lld bytes", url, s->media.size);

	size_rounded = s->media.size & ~511LL;
	if (s->disk) {
		if (size_rounded < 512) {
			set_error("media is too small for a USB disk (need 512 bytes or more)");
			goto fail;
		}
	} else if (size_rounded < 300LL * 2048) {
		set_error("media is too small for a CD-ROM (need 614400 bytes or more)");
		goto fail;
	}
	sectors = size_rounded / 512;
	if ((unsigned long long)sectors > (unsigned long long)ULONG_MAX) {
		set_error("media is too large for 32-bit NBD (%llu bytes max)",
			  (unsigned long long)ULONG_MAX * 512ULL);
		goto fail;
	}

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, s->sp) < 0) {
		set_error("socketpair: %s", strerror(errno));
		goto fail;
	}
	s->nbd_fd = open(o->dev, O_RDWR);
	if (s->nbd_fd < 0) {
		set_error("open %s: %s", o->dev, strerror(errno));
		goto fail;
	}
	if (ioctl(s->nbd_fd, NBD_SET_BLKSIZE, 512UL) < 0 ||
	    ioctl(s->nbd_fd, NBD_SET_SIZE_BLOCKS, (unsigned long)sectors) < 0 ||
	    ioctl(s->nbd_fd, NBD_SET_FLAGS,
		  (unsigned long)(NBD_FLAG_HAS_FLAGS | NBD_FLAG_READ_ONLY)) < 0 ||
	    ioctl(s->nbd_fd, NBD_SET_TIMEOUT, 60UL) < 0 ||
	    ioctl(s->nbd_fd, NBD_SET_SOCK, (unsigned long)s->sp[0]) < 0) {
		set_error("NBD setup ioctl failed on %s: %s", o->dev,
			  strerror(errno));
		goto fail;
	}
	close(s->sp[0]);
	s->sp[0] = -1;

	s->nbd_worker.fd = s->nbd_fd;
	if (pthread_create(&s->th_do_it, NULL, nbd_do_it_thread,
			   &s->nbd_worker) != 0) {
		set_error("cannot start NBD_DO_IT thread");
		goto fail;
	}
	s->do_it_started = 1;

	s->srv_worker.sock = s->sp[1];
	s->srv_worker.media = &s->media;
	if (pthread_create(&s->th_server, NULL, server_thread,
			   &s->srv_worker) != 0) {
		set_error("cannot start NBD server thread");
		goto fail;
	}
	s->server_started = 1;

	if (wait_nbd_size(o->dev, sectors) < 0) {
		set_error("NBD device %s did not become ready", o->dev);
		goto fail;
	}

	if (gadget_setup(&s->gadget, o->name, o->dev, s->disk) < 0) {
		char detail[512];
		snprintf(detail, sizeof(detail), "%s",
			 g_gadget_err[0] ? g_gadget_err : "unknown error");
		set_error("USB gadget setup failed on %s: %s", o->dev, detail);
		s->gadget.name[0] = '\0';
		goto fail;
	}

	snprintf(s->url, sizeof(s->url), "%s", url);
	s->size = s->media.size;
	s->running = 1;
	log_msg("%s ready on UDC %s (backing %s)",
		s->disk ? "USB disk" : "CD-ROM", s->gadget.udc, o->dev);
	return 0;

fail:
	session_stop(s);
	return -1;
}

/* ------------------------------------------------------------------ */
/* Tiny control web server                                            */
/* ------------------------------------------------------------------ */

static void url_decode(const char *in, char *out, size_t outsz)
{
	size_t i, j = 0;

	if (outsz == 0)
		return;
	for (i = 0; in[i] && j + 1 < outsz; i++) {
		if (in[i] == '+') {
			out[j++] = ' ';
		} else if (in[i] == '%' &&
			   isxdigit((unsigned char)in[i + 1]) &&
			   isxdigit((unsigned char)in[i + 2])) {
			char hex[3];
			hex[0] = in[i + 1];
			hex[1] = in[i + 2];
			hex[2] = '\0';
			out[j++] = (char)strtol(hex, NULL, 16);
			i += 2;
		} else {
			out[j++] = in[i];
		}
	}
	out[j] = '\0';
}

static void json_escape(const char *in, char *out, size_t outsz)
{
	size_t j = 0;

	if (outsz == 0)
		return;
	for (; *in && j + 2 < outsz; in++) {
		if (*in == '"' || *in == '\\') {
			out[j++] = '\\';
			out[j++] = *in;
		} else if ((unsigned char)*in >= 0x20) {
			out[j++] = *in;
		}
	}
	out[j] = '\0';
}

static void web_send(int fd, int code, const char *reason,
		     const char *ctype, const char *extra_hdr,
		     const char *body, size_t body_len)
{
	char hdr[1024];
	int n = snprintf(hdr, sizeof(hdr),
			 "HTTP/1.1 %d %s\r\n"
			 "Content-Type: %s\r\n"
			 "Content-Length: %zu\r\n"
			 "Connection: close\r\n"
			 "%s\r\n",
			 code, reason, ctype, body_len,
			 extra_hdr ? extra_hdr : "");
	if (n > 0 && (size_t)n < sizeof(hdr))
		write_full(fd, hdr, (size_t)n);
	if (body && body_len)
		write_full(fd, body, body_len);
}

static void web_send_text(int fd, int code, const char *reason,
			  const char *text)
{
	web_send(fd, code, reason, "text/plain; charset=utf-8", NULL,
		 text, strlen(text));
}

static int web_read_request(int fd, char method[16], char target[1024],
			    char *body, size_t body_cap, size_t *body_len)
{
	char buf[8192];
	size_t used = 0;
	char *hdr_end = NULL;
	size_t content_len = 0;

	body[0] = '\0';
	if (body_len)
		*body_len = 0;
	method[0] = target[0] = '\0';
	while (used < sizeof(buf) - 1) {
		ssize_t n = recv(fd, buf + used, sizeof(buf) - 1 - used, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		used += (size_t)n;
		buf[used] = '\0';
		hdr_end = strstr(buf, "\r\n\r\n");
		if (hdr_end)
			break;
	}
	if (!hdr_end)
		return -1;
	{
		char *line_end = strstr(buf, "\r\n");
		char *p;
		if (!line_end)
			return -1;
		*line_end = '\0';
		if (sscanf(buf, "%15s %1023s", method, target) != 2)
			return -1;
		p = line_end + 2;
		while (p < hdr_end) {
			char *e = strstr(p, "\r\n");
			if (!e || e > hdr_end)
				break;
			if (strncasecmp(p, "Content-Length:", 15) == 0) {
				long long v = strtoll(p + 15, NULL, 10);
				if (v > 0)
					content_len = (size_t)v;
			}
			p = e + 2;
		}
	}
	{
		unsigned char *start = (unsigned char *)(hdr_end + 4);
		size_t avail = (size_t)(buf + used - (char *)start);
		size_t need = content_len;
		size_t take;
		if (need > body_cap - 1)
			return -1;
		take = avail < need ? avail : need;
		if (take)
			memcpy(body, start, take);
		while (take < need) {
			ssize_t n = recv(fd, body + take, need - take, 0);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				break;
			take += (size_t)n;
		}
		body[take] = '\0';
		if (body_len)
			*body_len = take;
	}
	return 0;
}

static int get_param(const char *str, const char *name, char *out, size_t outsz)
{
	size_t nlen = strlen(name);
	const char *p = str;

	if (!p)
		return -1;
	while (*p) {
		const char *amp = strchr(p, '&');
		size_t plen = amp ? (size_t)(amp - p) : strlen(p);
		if (plen > nlen && strncmp(p, name, nlen) == 0 &&
		    p[nlen] == '=') {
			char raw[2048];
			size_t vlen = plen - nlen - 1;
			if (vlen >= sizeof(raw))
				vlen = sizeof(raw) - 1;
			memcpy(raw, p + nlen + 1, vlen);
			raw[vlen] = '\0';
			url_decode(raw, out, outsz);
			return 0;
		}
		if (!amp)
			break;
		p = amp + 1;
	}
	return -1;
}

static const char g_page_html[] =
"<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>DiskEmu Remote Media</title>"
"<style>"
"body{font-family:sans-serif;max-width:760px;margin:1em auto;padding:0 1em}"
"table{width:100%;border-collapse:collapse}"
"th,td{padding:.4em;border-bottom:1px solid #ccc;text-align:left}"
"td.url{word-break:break-all}td.mode{white-space:nowrap}"
".ok{color:#060}.error{color:#b00}.empty{color:#666}"
"input[type=text]{width:100%;max-width:520px;box-sizing:border-box}"
"#edit-box{border:1px solid #ccc;padding:0 1em 1em;margin:1em 0}"
"#url-frame{border:1px solid #ccc;max-height:60vh;overflow-y:auto}"
"#url-frame thead th{position:sticky;top:0;background:#f5f5f5}"
"</style></head><body>"
"<h2>DiskEmu Remote Media</h2>"
"<div id=\"status\">Loading...</div>"
"<p id=\"stop-row\" style=\"display:none\"><button id=\"stop-media\" type=\"button\">Unmount</button></p>"
"<p><button id=\"mount-selected\" type=\"button\">Mount selected URL</button> "
"<button id=\"save-config\" type=\"button\">Save configuration</button></p>"
"<div id=\"message\"></div>"
"<h3>Available URLs</h3>"
"<div id=\"url-frame\">"
"<table><thead><tr><th>Use</th><th>Name</th><th>Mode</th><th>URL</th><th></th></tr></thead>"
"<tbody id=\"url-list\"></tbody></table>"
"</div>"
"<div id=\"edit-box\" style=\"display:none\">"
"<h3>Edit URL</h3>"
"<p><input id=\"edit-name\" type=\"text\" placeholder=\"Name\"></p>"
"<p><input id=\"edit-url\" type=\"text\" placeholder=\"https://192.168.1.10/image.iso or file:///mnt/sdcard/image.iso\"></p>"
"<p><label>Mode <select id=\"edit-mode\">"
"<option value=\"cdrom\">CD-ROM</option>"
"<option value=\"disk\">USB disk</option>"
"</select></label></p>"
"<button id=\"save-edit\" type=\"button\">Apply edit</button> "
"<button id=\"cancel-edit\" type=\"button\">Cancel</button>"
"</div>"
"<h3>Add URL</h3>"
"<p><input id=\"new-name\" type=\"text\" placeholder=\"Name, for example Ubuntu ISO\"></p>"
"<p><input id=\"new-url\" type=\"text\" placeholder=\"https://192.168.1.10/image.iso or file:///mnt/sdcard/image.iso\"></p>"
"<p><label>Mode <select id=\"new-mode\">"
"<option value=\"\">Auto (from file type)</option>"
"<option value=\"cdrom\">CD-ROM</option>"
"<option value=\"disk\">USB disk</option>"
"</select></label></p>"
"<button id=\"add-url\" type=\"button\">Add URL</button>"
"<script src=\"/app.js\"></script>"
"</body></html>";

static const char g_app_js[] =
"(function () {\n"
"'use strict';\n"
"var config = { urls: [], last_used: '' };\n"
"var selectedUrl = '';\n"
"var statusEl = document.getElementById('status');\n"
"var stopRow = document.getElementById('stop-row');\n"
"var messageEl = document.getElementById('message');\n"
"var listEl = document.getElementById('url-list');\n"
"var nameInput = document.getElementById('new-name');\n"
"var urlInput = document.getElementById('new-url');\n"
"var newMode = document.getElementById('new-mode');\n"
"var editBoxEl = document.getElementById('edit-box');\n"
"var editName = document.getElementById('edit-name');\n"
"var editUrl = document.getElementById('edit-url');\n"
"var editMode = document.getElementById('edit-mode');\n"
"var editingUrl = '';\n"
"function setMessage(text, isError) {\n"
"  messageEl.textContent = text;\n"
"  messageEl.className = isError ? 'error' : 'ok';\n"
"}\n"
"function guessMode(url) {\n"
"  var path = String(url || '').split(/[?#]/)[0];\n"
"  var slash = path.lastIndexOf('/');\n"
"  var file = slash >= 0 ? path.slice(slash + 1) : path;\n"
"  var dot = file.lastIndexOf('.');\n"
"  if (dot >= 0) {\n"
"    var ext = file.slice(dot + 1).toLowerCase();\n"
"    if (ext === 'iso' || ext === 'udf') return 'cdrom';\n"
"  }\n"
"  return 'disk';\n"
"}\n"
"function modeLabel(mode) {\n"
"  return mode === 'disk' ? 'USB disk' : 'CD-ROM';\n"
"}\n"
"function selectedRadioUrl() {\n"
"  var radios = document.getElementsByName('url-choice');\n"
"  for (var i = 0; i < radios.length; i++) {\n"
"    if (radios[i].checked) return radios[i].value;\n"
"  }\n"
"  return '';\n"
"}\n"
"function findEntry(url) {\n"
"  for (var i = 0; i < config.urls.length; i++) {\n"
"    if (config.urls[i].url === url) return config.urls[i];\n"
"  }\n"
"  return null;\n"
"}\n"
"function renderConfig(preferred) {\n"
"  listEl.textContent = '';\n"
"  if (config.urls.length === 0) {\n"
"    var empty = document.createElement('tr');\n"
"    var cell = document.createElement('td');\n"
"    cell.colSpan = 5;\n"
"    cell.className = 'empty';\n"
"    cell.textContent = 'No saved URLs. Add one below.';\n"
"    empty.appendChild(cell);\n"
"    listEl.appendChild(empty);\n"
"    return;\n"
"  }\n"
"  var choice = preferred || selectedRadioUrl() || selectedUrl || config.last_used;\n"
"  if (choice && !findEntry(choice)) choice = config.urls[0].url;\n"
"  config.urls.forEach(function (item) {\n"
"    var row = document.createElement('tr');\n"
"    var useCell = document.createElement('td');\n"
"    var radio = document.createElement('input');\n"
"    radio.type = 'radio';\n"
"    radio.name = 'url-choice';\n"
"    radio.value = item.url;\n"
"    radio.checked = (item.url === choice);\n"
"    radio.addEventListener('change', function () { selectedUrl = item.url; });\n"
"    useCell.appendChild(radio);\n"
"    row.appendChild(useCell);\n"
"    var nameCell = document.createElement('td');\n"
"    nameCell.textContent = item.name;\n"
"    row.appendChild(nameCell);\n"
"    var modeCell = document.createElement('td');\n"
"    modeCell.className = 'mode';\n"
"    modeCell.textContent = modeLabel(item.mode);\n"
"    row.appendChild(modeCell);\n"
"    var urlCell = document.createElement('td');\n"
"    urlCell.className = 'url';\n"
"    urlCell.textContent = item.url;\n"
"    row.appendChild(urlCell);\n"
"    var actionCell = document.createElement('td');\n"
"    actionCell.className = 'actions';\n"
"    var edit = document.createElement('button');\n"
"    edit.type = 'button';\n"
"    edit.textContent = 'Edit';\n"
"    edit.addEventListener('click', function () { startEdit(item.url); });\n"
"    actionCell.appendChild(edit);\n"
"    actionCell.appendChild(document.createTextNode(' '));\n"
"    var del = document.createElement('button');\n"
"    del.type = 'button';\n"
"    del.textContent = 'Delete';\n"
"    del.addEventListener('click', function () { removeUrl(item.url); });\n"
"    actionCell.appendChild(del);\n"
"    row.appendChild(actionCell);\n"
"    listEl.appendChild(row);\n"
"  });\n"
"}\n"
"function requestJson(url, options) {\n"
"  return fetch(url, options).then(function (res) {\n"
"    return res.text().then(function (text) {\n"
"      if (!res.ok) throw new Error(text || ('Request failed: ' + res.status));\n"
"      return text ? JSON.parse(text) : null;\n"
"    });\n"
"  });\n"
"}\n"
"function refreshStatus() {\n"
"  return requestJson('/status').then(function (st) {\n"
"    var mounted = st.state === 'mounted';\n"
"    document.getElementById('mount-selected').disabled = mounted;\n"
"    if (mounted) {\n"
"      stopRow.style.display = '';\n"
"      statusEl.textContent = 'Mounted (' + modeLabel(st.mode) + '): ' + st.url + ' (' + st.size + ' bytes)';\n"
"    } else {\n"
"      stopRow.style.display = 'none';\n"
"      statusEl.textContent = 'Idle: no media mounted';\n"
"    }\n"
"  }).catch(function (err) { statusEl.textContent = err.message; });\n"
"}\n"
"function loadConfig() {\n"
"  return requestJson('/api/config').then(function (data) {\n"
"    var entries = [];\n"
"    if (data && Array.isArray(data.urls)) {\n"
"      entries = data.urls.filter(function (item) {\n"
"        return item && typeof item.name === 'string' && typeof item.url === 'string';\n"
"      }).map(function (item) {\n"
"        return {\n"
"          name: item.name,\n"
"          url: item.url,\n"
"          mode: (item.mode === 'cdrom' || item.mode === 'disk') ? item.mode : guessMode(item.url)\n"
"        };\n"
"      });\n"
"    }\n"
"    config.urls = entries;\n"
"    config.last_used = (data && typeof data.last_used === 'string') ? data.last_used : '';\n"
"    selectedUrl = config.last_used;\n"
"    renderConfig(config.last_used);\n"
"  }).catch(function (err) { setMessage(err.message, true); });\n"
"}\n"
"function addUrl() {\n"
"  var name = nameInput.value.trim();\n"
"  var url = urlInput.value.trim();\n"
"  if (!name) { setMessage('Enter a name for the URL.', true); return; }\n"
"  if (!/^(?:https?|file):\\/\\//i.test(url)) { setMessage('URL must start with http://, https://, or file://', true); return; }\n"
"  if (/\\s/.test(url)) { setMessage('URL must not contain spaces.', true); return; }\n"
"  if (findEntry(url)) { setMessage('This URL is already in the list.', true); return; }\n"
"  var mode = newMode.value || guessMode(url);\n"
"  config.urls.push({ name: name, url: url, mode: mode });\n"
"  setMessage('URL added as ' + modeLabel(mode) + '. Click Save configuration to write it to userdata.', false);\n"
"  selectedUrl = url;\n"
"  nameInput.value = '';\n"
"  urlInput.value = '';\n"
"  newMode.value = '';\n"
"  renderConfig(url);\n"
"}\n"
"function startEdit(url) {\n"
"  var entry = findEntry(url);\n"
"  if (!entry) return;\n"
"  editingUrl = url;\n"
"  editName.value = entry.name;\n"
"  editUrl.value = entry.url;\n"
"  editMode.value = entry.mode === 'disk' ? 'disk' : 'cdrom';\n"
"  editBoxEl.style.display = '';\n"
"  setMessage('Editing URL. Click Apply edit, then Save configuration.', false);\n"
"  editName.focus();\n"
"}\n"
"function saveEdit() {\n"
"  var entry = findEntry(editingUrl);\n"
"  if (!entry) { cancelEdit(); return; }\n"
"  var name = editName.value.trim();\n"
"  var url = editUrl.value.trim();\n"
"  var mode = editMode.value === 'disk' ? 'disk' : 'cdrom';\n"
"  if (!name) { setMessage('Enter a name for the URL.', true); return; }\n"
"  if (!/^(?:https?|file):\\/\\//i.test(url)) { setMessage('URL must start with http://, https://, or file://', true); return; }\n"
"  if (/\\s/.test(url)) { setMessage('URL must not contain spaces.', true); return; }\n"
"  if (url !== editingUrl && findEntry(url)) { setMessage('This URL is already in the list.', true); return; }\n"
"  var oldUrl = entry.url;\n"
"  entry.name = name;\n"
"  entry.url = url;\n"
"  entry.mode = mode;\n"
"  if (config.last_used === oldUrl) config.last_used = url;\n"
"  if (selectedUrl === oldUrl) selectedUrl = url;\n"
"  editingUrl = '';\n"
"  editBoxEl.style.display = 'none';\n"
"  renderConfig(url);\n"
"  setMessage('URL updated as ' + modeLabel(mode) + '. Click Save configuration to write it to userdata.', false);\n"
"}\n"
"function cancelEdit() {\n"
"  editingUrl = '';\n"
"  editBoxEl.style.display = 'none';\n"
"}\n"
"function removeUrl(url) {\n"
"  config.urls = config.urls.filter(function (item) { return item.url !== url; });\n"
"  if (config.last_used === url) config.last_used = '';\n"
"  if (editingUrl === url) cancelEdit();\n"
"  if (selectedUrl === url) {\n"
"    selectedUrl = config.last_used || (config.urls[0] ? config.urls[0].url : '');\n"
"  }\n"
"  renderConfig(selectedUrl);\n"
"  setMessage('URL removed. Click Save configuration to write it to userdata.', false);\n"
"}\n"
"function saveConfig() {\n"
"  var payload = JSON.stringify({ urls: config.urls, last_used: config.last_used });\n"
"  setMessage('Saving configuration...', false);\n"
"  requestJson('/api/config', {\n"
"    method: 'POST',\n"
"    headers: { 'Content-Type': 'application/json' },\n"
"    body: payload\n"
"  }).then(function (saved) {\n"
"    config.urls = saved.urls || [];\n"
"    config.last_used = saved.last_used || '';\n"
"    selectedUrl = config.last_used || selectedUrl;\n"
"    renderConfig(selectedUrl);\n"
"    setMessage('Configuration saved.', false);\n"
"  }).catch(function (err) { setMessage(err.message, true); });\n"
"}\n"
"function mountSelected() {\n"
"  var url = selectedRadioUrl();\n"
"  if (!url) { setMessage('Select a URL to mount.', true); return; }\n"
"  var entry = findEntry(url);\n"
"  var mode = entry ? entry.mode : guessMode(url);\n"
"  var body = 'url=' + encodeURIComponent(url) + '&mode=' + encodeURIComponent(mode);\n"
"  setMessage('Mounting ' + url + ' ...', false);\n"
"  fetch('/mount', {\n"
"    method: 'POST',\n"
"    headers: { 'Content-Type': 'application/x-www-form-urlencoded' },\n"
"    body: body\n"
"  }).then(function (res) {\n"
"    if (!res.ok) {\n"
"      return res.text().then(function (text) {\n"
"        throw new Error(text || ('Mount failed: ' + res.status));\n"
"      });\n"
"    }\n"
"    selectedUrl = url;\n"
"    config.last_used = url;\n"
"    renderConfig(url);\n"
"    return refreshStatus().then(function () {\n"
"      setMessage('Mounted ' + url + '. Click Save configuration to store last_used.', false);\n"
"    });\n"
"  }).catch(function (err) {\n"
"    setMessage(err.message, true);\n"
"    refreshStatus();\n"
"  });\n"
"}\n"
"function stopMedia() {\n"
"  fetch('/stop', { method: 'POST' }).then(function (res) {\n"
"    if (!res.ok) throw new Error('Unmount failed: ' + res.status);\n"
"    return refreshStatus().then(function () {\n"
"      setMessage('Media unmounted.', false);\n"
"    });\n"
"  }).catch(function (err) { setMessage(err.message, true); });\n"
"}\n"
"document.getElementById('add-url').addEventListener('click', addUrl);\n"
"document.getElementById('mount-selected').addEventListener('click', mountSelected);\n"
"document.getElementById('save-config').addEventListener('click', saveConfig);\n"
"document.getElementById('stop-media').addEventListener('click', stopMedia);\n"
"document.getElementById('save-edit').addEventListener('click', saveEdit);\n"
"document.getElementById('cancel-edit').addEventListener('click', cancelEdit);\n"
"urlInput.addEventListener('keydown', function (ev) {\n"
"  if (ev.key === 'Enter') { ev.preventDefault(); addUrl(); }\n"
"});\n"
"refreshStatus();\n"
"loadConfig();\n"
"})();\n";

static void web_send_page(int fd)
{
	web_send(fd, 200, "OK", "text/html; charset=utf-8", NULL,
		 g_page_html, sizeof(g_page_html) - 1);
}

static void handle_web_client(int fd, struct Session *s,
			      struct Options *opt, char *body, size_t body_cap)
{
	char method[16], target[1024];
	size_t body_len = 0;
	char path[1024];
	char *q;
	struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };

	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if (web_read_request(fd, method, target, body, body_cap, &body_len) < 0) {
		web_send_text(fd, 400, "Bad Request", "bad request\n");
		return;
	}
	snprintf(path, sizeof(path), "%s", target);
	q = strchr(path, '?');
	if (q)
		*q++ = '\0';

	if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
		web_send_page(fd);
	} else if (strcmp(path, "/app.js") == 0) {
		web_send(fd, 200, "OK", "application/javascript; charset=utf-8",
			 NULL, g_app_js, sizeof(g_app_js) - 1);
	} else if (strcmp(path, "/api/config") == 0) {
		char *json = malloc(CONFIG_STORE_MAX_PAYLOAD + 1);
		int n;

		if (!json) {
			web_send_text(fd, 500, "Internal Server Error",
				      "out of memory\n");
			return;
		}
		if (strcmp(method, "GET") == 0) {
			n = msd_config_to_json(&opt->config, json,
					       CONFIG_STORE_MAX_PAYLOAD + 1);
			if (n < 0) {
				free(json);
				web_send_text(fd, 500, "Internal Server Error",
					      "cannot encode configuration\n");
				return;
			}
			web_send(fd, 200, "OK", "application/json", NULL,
				 json, (size_t)n);
		} else if (strcmp(method, "POST") == 0) {
			struct MsdConfig next;

			msd_config_init(&next);
			if (msd_config_from_json(&next, body, body_len) < 0) {
				free(json);
				msd_config_free(&next);
				web_send_text(fd, 400, "Bad Request",
					      "invalid configuration json\n");
				return;
			}
			n = msd_config_to_json(&next, json,
					       CONFIG_STORE_MAX_PAYLOAD + 1);
			if (n < 0) {
				free(json);
				msd_config_free(&next);
				web_send_text(fd, 400, "Bad Request",
					      "configuration is too large\n");
				return;
			}
			if (config_store_save(json, (size_t)n) < 0) {
				char msg[256];
				snprintf(msg, sizeof(msg),
					 "cannot save configuration: %s\n",
					 strerror(errno));
				free(json);
				msd_config_free(&next);
				web_send_text(fd, 500, "Internal Server Error",
					      msg);
				return;
			}
			msd_config_free(&opt->config);
			opt->config = next;
			log_msg("configuration saved (%d bytes)", n);
			web_send(fd, 200, "OK", "application/json", NULL,
				 json, (size_t)n);
		} else {
			web_send_text(fd, 405, "Method Not Allowed",
				      "GET or POST only\n");
		}
		free(json);
	} else if (strcmp(path, "/status") == 0) {
		char json[4096];
		char esc_url[2200];
		int n;
		esc_url[0] = '\0';
		if (s->running) {
			json_escape(s->url, esc_url, sizeof(esc_url));
			n = snprintf(json, sizeof(json),
				     "{\"state\":\"mounted\",\"mode\":\"%s\","
				     "\"url\":\"%s\",\"size\":%lld}\n",
				     s->disk ? "disk" : "cdrom", esc_url, s->size);
		} else {
			n = snprintf(json, sizeof(json),
				     "{\"state\":\"idle\"}\n");
		}
		if (n < 0)
			n = 0;
		web_send(fd, 200, "OK", "application/json", NULL, json,
			 (size_t)n);
	} else if (strcmp(path, "/mount") == 0) {
		char url[2048];
		char mode[16];
		int have = -1;
		int have_mode = -1;
		int disk = opt->disk;
		if (strcmp(method, "POST") == 0)
			have = get_param(body, "url", url, sizeof(url));
		if (have < 0 && q)
			have = get_param(q, "url", url, sizeof(url));
		if (have < 0 || url[0] == '\0') {
			web_send_text(fd, 400, "Bad Request",
				      "missing url parameter\n");
			return;
		}
		if (strcmp(method, "POST") == 0)
			have_mode = get_param(body, "mode", mode, sizeof(mode));
		if (have_mode < 0 && q)
			have_mode = get_param(q, "mode", mode, sizeof(mode));
		if (have_mode == 0) {
			if (strcmp(mode, "disk") == 0)
				disk = 1;
			else if (strcmp(mode, "cdrom") == 0)
				disk = 0;
			else {
				web_send_text(fd, 400, "Bad Request",
					      "bad mode parameter\n");
				return;
			}
		} else {
			/* No mode given: use the mode saved for this image. */
			disk = strcmp(msd_config_url_mode(&opt->config, url),
				      "disk") == 0;
		}
		if (s->running) {
			log_msg("replacing mounted media with %s", url);
			session_stop(s);
		}
		g_last_error[0] = '\0';
		if (session_start(s, url, opt, 0, disk) < 0) {
			char msg[1024];
			snprintf(msg, sizeof(msg), "%s\n",
				 g_last_error[0] ? g_last_error : "mount failed");
			web_send_text(fd, 500, "Internal Server Error", msg);
			return;
		}
		if (msd_config_set_last(&opt->config, url) < 0)
			opt->config.last_used[0] = '\0';
		web_send(fd, 303, "See Other", "text/plain; charset=utf-8",
			 "Location: /\r\n", "", 0);
	} else if (strcmp(path, "/stop") == 0) {
		g_last_error[0] = '\0';
		session_stop(s);
		web_send(fd, 303, "See Other", "text/plain; charset=utf-8",
			 "Location: /\r\n", "", 0);
	} else {
		web_send_text(fd, 404, "Not Found", "not found\n");
	}
}

static int web_listen(int port)
{
	int fd, one = 1;
	struct sockaddr_in addr;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		log_msg("socket: %s", strerror(errno));
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)port);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		log_msg("bind port %d: %s", port, strerror(errno));
		close(fd);
		return -1;
	}
	if (listen(fd, 4) < 0) {
		log_msg("listen: %s", strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

int main(int argc, char **argv)
{
	struct Options opt;
	struct Session session;
	sigset_t set;
	int sig;

	if (parse_options(argc, argv, &opt) < 0)
		return 1;
	signal(SIGPIPE, SIG_IGN);

	/* Block termination signals before any thread is created. */
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGHUP);
	pthread_sigmask(SIG_BLOCK, &set, NULL);

	if (setvbuf(stderr, NULL, _IOLBF, 0) != 0) { /* ignore */ }
	if (opt.daemonize)
		daemonize(opt.logfile);
	session_reset(&session);
	if (opt.mode == MODE_WEB)
		load_saved_options(&opt);

	if (opt.mode == MODE_SERVE) {
		if (session_start(&session, opt.url, &opt,
				  opt.probe_timeout, opt.disk) < 0) {
			log_msg("startup failed");
			return 1;
		}
		write_pidfile(opt.pidfile);
		if (sigwait(&set, &sig) == 0)
			g_stop = 1;
		log_msg("stopping");
		session_stop(&session);
		if (opt.pidfile && opt.pidfile[0])
			unlink(opt.pidfile);
		return 0;
	}

	/* web mode: control server only, media is mounted on demand. */
	{
		int listen_fd;
		char *web_body;

		/* Detach the default RNDIS gadget so the port is free
		 * for the CD-ROM gadget. */
		if (ensure_configfs() == 0)
			gadget_unbind_others(opt.name);

		web_body = malloc(CONFIG_STORE_MAX_PAYLOAD + 1);
		if (!web_body) {
			log_msg("out of memory for request buffer");
			return 1;
		}
		listen_fd = web_listen(opt.port);
		if (listen_fd < 0) {
			free(web_body);
			return 1;
		}
		log_msg("control server listening on port %d", opt.port);
		write_pidfile(opt.pidfile);

		while (!g_stop) {
			struct pollfd pfd;
			struct timespec zero = { 0, 0 };
			int pr;

			sig = sigtimedwait(&set, NULL, &zero);
			if (sig > 0) {
				g_stop = 1;
				break;
			}
			pfd.fd = listen_fd;
			pfd.events = POLLIN;
			pfd.revents = 0;
			pr = poll(&pfd, 1, 200);
			if (pr < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (pr > 0 && (pfd.revents & POLLIN)) {
				int cfd = accept(listen_fd, NULL, NULL);
				if (cfd < 0)
					continue;
				handle_web_client(cfd, &session, &opt, web_body,
						  CONFIG_STORE_MAX_PAYLOAD + 1);
				close(cfd);
			}
		}
		log_msg("stopping");
		session_stop(&session);
		close(listen_fd);
		if (opt.pidfile && opt.pidfile[0])
			unlink(opt.pidfile);
		free(web_body);
		msd_config_free(&opt.config);
	}
	return 0;
}
