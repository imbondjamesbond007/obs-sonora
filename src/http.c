/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "http.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

void http_resp_free(struct http_resp *r)
{
	free(r->body);
	free(r->content_type);
	free(r->headers);
	free(r->error);
	r->body = r->content_type = r->headers = r->error = NULL;
	r->len = 0;
	r->status = 0;
}

bool http_resp_header(const struct http_resp *r, const char *name, char *out, size_t n)
{
	if (!r || !r->headers || !name || !n)
		return false;
	size_t nl = strlen(name);
	for (const char *line = r->headers; *line;) {
		const char *end = strchr(line, '\n');
		size_t ll = end ? (size_t)(end - line) : strlen(line);
		if (ll > nl && line[nl] == ':') {
			bool match = true;
			for (size_t i = 0; i < nl && match; i++)
				match = tolower((unsigned char)line[i]) == tolower((unsigned char)name[i]);
			if (match) {
				const char *v = line + nl + 1;
				const char *ve = line + ll;
				while (v < ve && (*v == ' ' || *v == '\t'))
					v++;
				while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t'))
					ve--;
				size_t vl = (size_t)(ve - v);
				if (vl >= n)
					vl = n - 1;
				memcpy(out, v, vl);
				out[vl] = 0;
				return true;
			}
		}
		if (!end)
			break;
		line = end + 1;
	}
	return false;
}

/* Scans one SSE data line for the markers of a JSON-RPC response (not a notification). */
static void scan_data(const char *d, size_t n, bool *id, bool *res)
{
	for (size_t i = 0; i < n; i++) {
		if (i + 4 <= n && !strncmp(d + i, "\"id\"", 4))
			*id = true;
		else if ((i + 8 <= n && !strncmp(d + i, "\"result\"", 8)) || (i + 7 <= n && !strncmp(d + i, "\"error\"", 7)))
			*res = true;
	}
}

bool http_sse_has_response(const char *buf, size_t len)
{
	size_t start = 0;
	for (size_t i = 0; i < len; i++) {
		size_t skip = 0;
		if (buf[i] == '\n' && i + 1 < len && buf[i + 1] == '\n')
			skip = 2;
		else if (buf[i] == '\n' && i + 2 < len && buf[i + 1] == '\r' && buf[i + 2] == '\n')
			skip = 3;
		if (!skip)
			continue;
		/* a complete event: buf[start .. i] */
		bool id = false, res = false;
		for (size_t k = start; k < i;) {
			size_t e = k;
			while (e < i && buf[e] != '\n')
				e++;
			if (e - k >= 5 && !strncmp(buf + k, "data:", 5))
				scan_data(buf + k + 5, e - k - 5, &id, &res);
			k = e + 1;
		}
		if (id && res)
			return true;
		start = i + skip;
		i = start - 1;
	}
	return false;
}
