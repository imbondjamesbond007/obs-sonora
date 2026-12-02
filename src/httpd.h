/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Tiny HTTP/1.1 server bound to 127.0.0.1 only: one thread, select(), Connection: close, plus Server-Sent
   Events pushed at a fixed rate. Serves SONORA's dock, overlay and the sign-in redirect. */
#pragma once
#include "util.h"
#include <stdbool.h>

struct httpd_req {
	const char *method, *path, *query, *host, *origin;
	const char *body;
	size_t body_len;
};

struct httpd_resp {
	int status;
	char ctype[64];
	struct sbuf body;       /* text body */
	unsigned char *bin;     /* or binary body (freed by the server) */
	size_t bin_len;
	char extra[256];        /* extra header lines, each ending in \r\n */
	bool sse;               /* keep the connection open for Server-Sent Events */
};

typedef void (*httpd_handler)(void *ud, const struct httpd_req *req, struct httpd_resp *resp);
/* Fills one SSE "data" payload (single line JSON). Called once per tick when clients are connected. */
typedef void (*httpd_sse_fn)(void *ud, struct sbuf *payload);

struct httpd;
/* Tries port, then up to 9 ports above it. */
struct httpd *httpd_start(int port, int sse_hz, httpd_handler h, httpd_sse_fn sse, void *ud, char **err);
int httpd_port(struct httpd *s);
void httpd_stop(struct httpd *s);
