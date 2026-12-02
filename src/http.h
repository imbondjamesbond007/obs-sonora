/* SPDX-License-Identifier: GPL-3.0-or-later */
/* HTTP client interface. The plugin uses WinHTTP (http_win.c); tests plug in a fake. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

struct http_resp {
	int status;           /* 0 = network failure */
	char *body;           /* NUL-terminated (may contain binary data before the NUL) */
	size_t len;
	char *content_type;
	char *headers;        /* raw response headers ("Name: value\r\n" lines), may be NULL */
	char *error;          /* set on network failure */
};

/* headers: "Name: value\r\n" lines, may be NULL. Returns false on network failure (resp->error set). */
typedef bool (*http_fn)(void *ud, const char *method, const char *url, const char *headers, const void *body,
			size_t body_len, struct http_resp *resp);

void http_resp_free(struct http_resp *r);
/* Copies the value of response header `name` (case-insensitive) into out. False if absent. */
bool http_resp_header(const struct http_resp *r, const char *name, char *out, size_t n);
/* True once an SSE body holds a complete event carrying a JSON-RPC response (a message with "id" and a
   "result" or "error"), so a client can stop reading a stream the server leaves open. */
bool http_sse_has_response(const char *buf, size_t len);

#ifdef _WIN32
bool http_win_request(void *ud, const char *method, const char *url, const char *headers, const void *body,
		      size_t body_len, struct http_resp *resp);
void http_win_shutdown(void);
#endif
