/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "httpd.h"
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
static int sock_err(void) { return WSAGetLastError(); }
#define WOULD_BLOCK(e) ((e) == WSAEWOULDBLOCK)
static void sock_nonblock(sock_t s) { u_long one = 1; ioctlsocket(s, FIONBIO, &one); }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
static int sock_err(void) { return errno; }
#define WOULD_BLOCK(e) ((e) == EAGAIN || (e) == EWOULDBLOCK)
static void sock_nonblock(sock_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

#define MAX_CLIENTS 48
#define MAX_REQ (64 * 1024)

struct client {
	sock_t s;
	struct sbuf in;
	bool sse;
	uint64_t since_ns;
};

struct httpd {
	sock_t ls;
	int port, hz;
	httpd_handler h;
	httpd_sse_fn sse;
	void *ud;
	struct client c[MAX_CLIENTS];
	plat_thread_t th;
	plat_mutex_t m;
	bool quit;
};

static bool send_all(sock_t s, const char *d, size_t n)
{
	uint64_t deadline = plat_now_ns() + 2000000000ULL; /* local client: 2 s is plenty */
	while (n) {
		int r = send(s, d, (int)(n > 65536 ? 65536 : n), 0);
		if (r > 0) {
			d += r;
			n -= (size_t)r;
			continue;
		}
		if (r < 0 && WOULD_BLOCK(sock_err()) && plat_now_ns() < deadline) {
			plat_sleep_ms(2);
			continue;
		}
		return false;
	}
	return true;
}

static const char *reason(int st)
{
	switch (st) {
	case 200: return "OK";
	case 204: return "No Content";
	case 302: return "Found";
	case 400: return "Bad Request";
	case 403: return "Forbidden";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 413: return "Payload Too Large";
	case 503: return "Service Unavailable";
	default: return "Error";
	}
}

static void drop(struct client *c)
{
	if (c->s != BAD_SOCK)
		sock_close(c->s);
	c->s = BAD_SOCK;
	sb_free(&c->in);
	c->sse = false;
}

static int ci_ncmp(const char *a, const char *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		int x = (unsigned char)a[i], y = (unsigned char)b[i];
		if (x >= 'A' && x <= 'Z')
			x += 32;
		if (y >= 'A' && y <= 'Z')
			y += 32;
		if (x != y || !x)
			return x - y;
	}
	return 0;
}

static const char *find_header(const char *head, const char *name, size_t *len)
{
	size_t nl = strlen(name);
	for (const char *p = strstr(head, "\r\n"); p && p[2]; p = strstr(p + 2, "\r\n")) {
		const char *line = p + 2;
		if (line[0] == '\r')
			break;
		if (ci_ncmp(line, name, nl) == 0 && line[nl] == ':') {
			const char *v = line + nl + 1;
			while (*v == ' ')
				v++;
			const char *e = strstr(v, "\r\n");
			*len = e ? (size_t)(e - v) : strlen(v);
			return v;
		}
	}
	return NULL;
}

/* Returns true when the request was handled (connection may be kept for SSE). */
static bool try_handle(struct httpd *s, struct client *c)
{
	char *hdr_end = strstr(c->in.s, "\r\n\r\n");
	if (!hdr_end)
		return false;
	size_t head_len = (size_t)(hdr_end - c->in.s) + 4;
	size_t cl_len = 0;
	const char *cl = find_header(c->in.s, "Content-Length", &cl_len);
	size_t body_len = cl ? (size_t)strtoul(cl, NULL, 10) : 0;
	if (body_len > MAX_REQ)
		body_len = MAX_REQ;
	if (c->in.len < head_len + body_len)
		return false;

	/* request line */
	char method[16] = {0}, target[2048] = {0};
	if (sscanf(c->in.s, "%15s %2047s", method, target) != 2) {
		drop(c);
		return true;
	}
	char *q = strchr(target, '?');
	if (q)
		*q++ = 0;
	size_t hl = 0, ol = 0;
	const char *hv = find_header(c->in.s, "Host", &hl);
	const char *ov = find_header(c->in.s, "Origin", &ol);
	char *host = hv ? xstrndup(hv, hl) : xstrdup("");
	char *origin = ov ? xstrndup(ov, ol) : NULL;
	char *path = url_decode(target, strlen(target));

	struct httpd_req req = {method, path, q ? q : "", host, origin, c->in.s + head_len, body_len};
	struct httpd_resp resp;
	memset(&resp, 0, sizeof(resp));
	resp.status = 200;
	snprintf(resp.ctype, sizeof resp.ctype, "text/plain; charset=utf-8");

	/* DNS-rebinding guard: only answer requests addressed to the loopback host */
	char ok1[64], ok2[64];
	snprintf(ok1, sizeof ok1, "127.0.0.1:%d", s->port);
	snprintf(ok2, sizeof ok2, "localhost:%d", s->port);
	if (!str_eq(host, ok1) && !str_eq(host, ok2)) {
		resp.status = 403;
		sb_puts(&resp.body, "forbidden host");
	} else {
		s->h(s->ud, &req, &resp);
	}

	struct sbuf out = {0};
	sb_printf(&out, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n%s",
		  resp.status, reason(resp.status), resp.ctype, resp.extra);
	if (resp.sse) {
		sb_puts(&out, "Connection: keep-alive\r\n\r\nretry: 1000\n\n");
		bool ok = send_all(c->s, out.s, out.len);
		sb_free(&out);
		sb_free(&c->in);
		c->sse = ok;
		c->since_ns = plat_now_ns();
		if (!ok)
			drop(c);
	} else {
		size_t blen = resp.bin ? resp.bin_len : resp.body.len;
		sb_printf(&out, "Content-Length: %zu\r\nConnection: close\r\n\r\n", blen);
		bool ok = send_all(c->s, out.s, out.len);
		if (ok && blen && !str_eq(method, "HEAD"))
			send_all(c->s, resp.bin ? (const char *)resp.bin : resp.body.s, blen);
		sb_free(&out);
		drop(c);
	}
	free(resp.bin);
	sb_free(&resp.body);
	free(host);
	free(origin);
	free(path);
	return true;
}

static void *server_main(void *arg)
{
	struct httpd *s = arg;
	uint64_t tick_ns = 1000000000ULL / (uint64_t)(s->hz > 0 ? s->hz : 15);
	uint64_t next_tick = plat_now_ns() + tick_ns;
	char buf[8192];
	for (;;) {
		plat_mutex_lock(&s->m);
		bool quit = s->quit;
		plat_mutex_unlock(&s->m);
		if (quit)
			break;
		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(s->ls, &rf);
		sock_t maxfd = s->ls;
		for (int i = 0; i < MAX_CLIENTS; i++)
			if (s->c[i].s != BAD_SOCK) {
				FD_SET(s->c[i].s, &rf);
				if (s->c[i].s > maxfd)
					maxfd = s->c[i].s;
			}
		uint64_t now = plat_now_ns();
		uint64_t wait = next_tick > now ? next_tick - now : 0;
		struct timeval tv = {0, (long)(wait / 1000ULL)};
		int n = select((int)maxfd + 1, &rf, NULL, NULL, &tv);
		if (n > 0 && FD_ISSET(s->ls, &rf)) {
			sock_t cs = accept(s->ls, NULL, NULL);
			if (cs != BAD_SOCK) {
				int slot = -1;
				for (int i = 0; i < MAX_CLIENTS && slot < 0; i++)
					if (s->c[i].s == BAD_SOCK)
						slot = i;
				if (slot < 0) {
					sock_close(cs);
				} else {
					sock_nonblock(cs);
					s->c[slot].s = cs;
					s->c[slot].since_ns = plat_now_ns();
				}
			}
		}
		for (int i = 0; n > 0 && i < MAX_CLIENTS; i++) {
			struct client *c = &s->c[i];
			if (c->s == BAD_SOCK || !FD_ISSET(c->s, &rf))
				continue;
			int r = recv(c->s, buf, sizeof buf, 0);
			if (r <= 0) {
				if (r < 0 && WOULD_BLOCK(sock_err()))
					continue;
				drop(c);
				continue;
			}
			if (c->sse)
				continue; /* nothing expected from an event-stream client */
			sb_putn(&c->in, buf, (size_t)r);
			if (c->in.len > MAX_REQ + 8192) {
				drop(c);
				continue;
			}
			try_handle(s, c);
		}
		now = plat_now_ns();
		/* drop half-open/slow clients */
		for (int i = 0; i < MAX_CLIENTS; i++)
			if (s->c[i].s != BAD_SOCK && !s->c[i].sse && now - s->c[i].since_ns > 10000000000ULL)
				drop(&s->c[i]);
		if (now >= next_tick) {
			next_tick = now + tick_ns;
			bool any = false;
			for (int i = 0; i < MAX_CLIENTS; i++)
				any |= s->c[i].sse;
			if (any && s->sse) {
				struct sbuf p = {0}, ev = {0};
				s->sse(s->ud, &p);
				sb_puts(&ev, "data: ");
				sb_putn(&ev, p.s ? p.s : "{}", p.s ? p.len : 2);
				sb_puts(&ev, "\n\n");
				for (int i = 0; i < MAX_CLIENTS; i++)
					if (s->c[i].sse && !send_all(s->c[i].s, ev.s, ev.len))
						drop(&s->c[i]);
				sb_free(&p);
				sb_free(&ev);
			}
		}
	}
	for (int i = 0; i < MAX_CLIENTS; i++)
		drop(&s->c[i]);
	return NULL;
}

struct httpd *httpd_start(int port, int sse_hz, httpd_handler h, httpd_sse_fn sse, void *ud, char **err)
{
#ifdef _WIN32
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
		*err = xstrdup("Windows networking (Winsock) is unavailable.");
		return NULL;
	}
#endif
	struct httpd *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->h = h;
	s->sse = sse;
	s->ud = ud;
	s->hz = sse_hz;
	for (int i = 0; i < MAX_CLIENTS; i++)
		s->c[i].s = BAD_SOCK;
	s->ls = BAD_SOCK;
	for (int k = 0; k < 10 && s->ls == BAD_SOCK; k++) {
		sock_t ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (ls == BAD_SOCK)
			break;
#ifdef _WIN32
		int one = 1; /* nobody else may bind the same port while we use it */
		setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one);
#else
		int one = 1;
		setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
		struct sockaddr_in a;
		memset(&a, 0, sizeof a);
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = htons((unsigned short)(port + k));
		if (bind(ls, (struct sockaddr *)&a, sizeof a) == 0 && listen(ls, 16) == 0) {
			s->ls = ls;
			s->port = port + k;
		} else {
			sock_close(ls);
		}
	}
	if (s->ls == BAD_SOCK) {
		*err = xstrdup("Couldn't open SONORA's local port (another program may be using it).");
		free(s);
		return NULL;
	}
	sock_nonblock(s->ls);
	plat_mutex_init(&s->m);
	if (!plat_thread_create(&s->th, server_main, s)) {
		sock_close(s->ls);
		free(s);
		*err = xstrdup("Couldn't start SONORA's local server thread.");
		return NULL;
	}
	return s;
}

int httpd_port(struct httpd *s)
{
	return s ? s->port : 0;
}

void httpd_stop(struct httpd *s)
{
	if (!s)
		return;
	plat_mutex_lock(&s->m);
	s->quit = true;
	plat_mutex_unlock(&s->m);
	plat_thread_join(s->th);
	sock_close(s->ls);
	plat_mutex_destroy(&s->m);
	free(s);
#ifdef _WIN32
	WSACleanup();
#endif
}
