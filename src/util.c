/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "util.h"
#include "plat.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

static void sb_grow(struct sbuf *b, size_t extra)
{
	size_t need = b->len + extra + 1;
	if (need <= b->cap)
		return;
	size_t cap = b->cap ? b->cap : 64;
	while (cap < need)
		cap *= 2;
	char *s = realloc(b->s, cap);
	if (!s)
		abort();
	b->s = s;
	b->cap = cap;
}

void sb_putn(struct sbuf *b, const char *s, size_t n)
{
	sb_grow(b, n);
	memcpy(b->s + b->len, s, n);
	b->len += n;
	b->s[b->len] = 0;
}

void sb_puts(struct sbuf *b, const char *s)
{
	if (s)
		sb_putn(b, s, strlen(s));
	else
		sb_grow(b, 0), b->s[b->len] = 0;
}

void sb_printf(struct sbuf *b, const char *fmt, ...)
{
	va_list ap;
	sb_grow(b, 128);
	va_start(ap, fmt);
	int n = vsnprintf(b->s + b->len, b->cap - b->len, fmt, ap);
	va_end(ap);
	if (n < 0) {
		b->s[b->len] = 0;
		return;
	}
	if ((size_t)n >= b->cap - b->len) {
		sb_grow(b, (size_t)n);
		va_start(ap, fmt);
		vsnprintf(b->s + b->len, b->cap - b->len, fmt, ap);
		va_end(ap);
	}
	b->len += (size_t)n;
}

void sb_json_str(struct sbuf *b, const char *s)
{
	sb_putn(b, "\"", 1);
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		switch (*p) {
		case '"': sb_putn(b, "\\\"", 2); break;
		case '\\': sb_putn(b, "\\\\", 2); break;
		case '\n': sb_putn(b, "\\n", 2); break;
		case '\r': sb_putn(b, "\\r", 2); break;
		case '\t': sb_putn(b, "\\t", 2); break;
		case '<': sb_putn(b, "\\u003c", 6); break; /* safe to embed in HTML */
		default:
			if (*p < 0x20)
				sb_printf(b, "\\u%04x", *p);
			else
				sb_putn(b, (const char *)p, 1);
		}
	}
	sb_putn(b, "\"", 1);
}

void sb_urlenc(struct sbuf *b, const char *s)
{
	static const char hex[] = "0123456789ABCDEF";
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		unsigned char c = *p;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
		    c == '.' || c == '~') {
			sb_putn(b, (const char *)p, 1);
		} else {
			char e[3] = {'%', hex[c >> 4], hex[c & 15]};
			sb_putn(b, e, 3);
		}
	}
}

char *sb_take(struct sbuf *b)
{
	if (!b->s)
		return xstrdup("");
	char *s = b->s;
	b->s = NULL;
	b->len = b->cap = 0;
	return s;
}

void sb_free(struct sbuf *b)
{
	free(b->s);
	b->s = NULL;
	b->len = b->cap = 0;
}

char *xstrdup(const char *s)
{
	return s ? xstrndup(s, strlen(s)) : NULL;
}

char *xstrndup(const char *s, size_t n)
{
	if (!s)
		return NULL;
	char *r = malloc(n + 1);
	if (!r)
		abort();
	memcpy(r, s, n);
	r[n] = 0;
	return r;
}

bool str_eq(const char *a, const char *b)
{
	if (!a || !b)
		return a == b;
	return strcmp(a, b) == 0;
}

void str_set(char **dst, const char *src)
{
	char *n = xstrdup(src);
	free(*dst);
	*dst = n;
}

char *b64url_encode(const uint8_t *d, size_t n)
{
	static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	char *o = malloc((n + 2) / 3 * 4 + 1), *p = o;
	if (!o)
		abort();
	size_t i = 0;
	for (; i + 2 < n; i += 3) {
		uint32_t v = (uint32_t)d[i] << 16 | (uint32_t)d[i + 1] << 8 | d[i + 2];
		*p++ = t[v >> 18];
		*p++ = t[(v >> 12) & 63];
		*p++ = t[(v >> 6) & 63];
		*p++ = t[v & 63];
	}
	if (n - i == 1) {
		uint32_t v = (uint32_t)d[i] << 16;
		*p++ = t[v >> 18];
		*p++ = t[(v >> 12) & 63];
	} else if (n - i == 2) {
		uint32_t v = (uint32_t)d[i] << 16 | (uint32_t)d[i + 1] << 8;
		*p++ = t[v >> 18];
		*p++ = t[(v >> 12) & 63];
		*p++ = t[(v >> 6) & 63];
	}
	*p = 0;
	return o;
}

char *hex_encode(const uint8_t *d, size_t n)
{
	static const char h[] = "0123456789abcdef";
	char *o = malloc(n * 2 + 1);
	if (!o)
		abort();
	for (size_t i = 0; i < n; i++) {
		o[2 * i] = h[d[i] >> 4];
		o[2 * i + 1] = h[d[i] & 15];
	}
	o[n * 2] = 0;
	return o;
}

/* days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's algorithm) */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = (unsigned)(y - era * 400);
	const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int64_t)doe - 719468;
}

int64_t iso8601_to_unix(const char *s)
{
	int Y, M, D, h, m, sec;
	if (!s || sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &Y, &M, &D, &h, &m, &sec) != 6)
		return 0;
	int64_t t = days_from_civil(Y, (unsigned)M, (unsigned)D) * 86400 + h * 3600 + m * 60 + sec;
	const char *p = s + 19;
	if (*p == '.')
		while (*++p >= '0' && *p <= '9')
			;
	if (*p == '+' || *p == '-') {
		int oh = 0, om = 0;
		if (sscanf(p + 1, "%2d:%2d", &oh, &om) >= 1)
			t -= (*p == '+' ? 1 : -1) * (oh * 3600 + om * 60);
	}
	return t;
}

int64_t unix_now(void)
{
	return (int64_t)time(NULL);
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

char *url_decode(const char *s, size_t n)
{
	char *o = malloc(n + 1), *p = o;
	if (!o)
		abort();
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '%' && i + 2 < n && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
			*p++ = (char)(hexval(s[i + 1]) * 16 + hexval(s[i + 2]));
			i += 2;
		} else if (s[i] == '+') {
			*p++ = ' ';
		} else {
			*p++ = s[i];
		}
	}
	*p = 0;
	return o;
}

char *query_get(const char *q, const char *key)
{
	if (!q || !key)
		return NULL;
	size_t kl = strlen(key);
	const char *p = q;
	while (*p) {
		const char *end = strchr(p, '&');
		size_t seg = end ? (size_t)(end - p) : strlen(p);
		if (seg >= kl && strncmp(p, key, kl) == 0 && (seg == kl || p[kl] == '='))
			return seg == kl ? xstrdup("") : url_decode(p + kl + 1, seg - kl - 1);
		p += seg;
		if (*p == '&')
			p++;
	}
	return NULL;
}

char *read_file(const char *path, size_t *len)
{
	FILE *f = plat_fopen(path, "rb");
	if (!f)
		return NULL;
	struct sbuf b = {0};
	char tmp[16384];
	size_t n;
	while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0)
		sb_putn(&b, tmp, n);
	fclose(f);
	if (len)
		*len = b.len;
	return sb_take(&b);
}

bool write_file(const char *path, const void *data, size_t len)
{
	struct sbuf tmp = {0};
	sb_printf(&tmp, "%s.tmp", path);
	FILE *f = plat_fopen(tmp.s, "wb");
	bool ok = f && fwrite(data, 1, len, f) == len;
	if (f)
		ok = (fclose(f) == 0) && ok;
	if (ok) {
#ifdef _WIN32
		int nw1 = MultiByteToWideChar(CP_UTF8, 0, tmp.s, -1, NULL, 0);
		int nw2 = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
		wchar_t *w1 = malloc(nw1 * sizeof(wchar_t)), *w2 = malloc(nw2 * sizeof(wchar_t));
		MultiByteToWideChar(CP_UTF8, 0, tmp.s, -1, w1, nw1);
		MultiByteToWideChar(CP_UTF8, 0, path, -1, w2, nw2);
		ok = MoveFileExW(w1, w2, MOVEFILE_REPLACE_EXISTING) != 0;
		free(w1);
		free(w2);
#else
		ok = rename(tmp.s, path) == 0;
#endif
	}
	sb_free(&tmp);
	return ok;
}
