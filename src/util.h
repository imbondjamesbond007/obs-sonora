/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Small string/encoding helpers shared by the SONORA core. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct sbuf {
	char *s;
	size_t len, cap;
};
void sb_putn(struct sbuf *b, const char *s, size_t n);
void sb_puts(struct sbuf *b, const char *s);
void sb_printf(struct sbuf *b, const char *fmt, ...);
/* Appends s as a JSON string literal, including the quotes. NULL becomes "". */
void sb_json_str(struct sbuf *b, const char *s);
/* Appends s URL-encoded (RFC 3986 unreserved characters kept). */
void sb_urlenc(struct sbuf *b, const char *s);
char *sb_take(struct sbuf *b); /* returns the string (never NULL) and resets b */
void sb_free(struct sbuf *b);

char *xstrdup(const char *s);          /* NULL-safe strdup */
char *xstrndup(const char *s, size_t n);
bool str_eq(const char *a, const char *b); /* NULL-safe */
void str_set(char **dst, const char *src); /* free *dst, copy src */

char *b64url_encode(const uint8_t *data, size_t n); /* no padding */
char *hex_encode(const uint8_t *data, size_t n);

/* "2022-12-22T11:01:48Z" / "...48.123Z" / "...48+00:00" -> unix seconds; 0 on failure. */
int64_t iso8601_to_unix(const char *s);
int64_t unix_now(void);

/* Value of key in an x-www-form/query string ("a=1&b=2"), URL-decoded; malloc'd or NULL. */
char *query_get(const char *query, const char *key);
char *url_decode(const char *s, size_t n);

/* Whole-file helpers (UTF-8 paths). read_file returns a NUL-terminated buffer. */
char *read_file(const char *path, size_t *len);
bool write_file(const char *path, const void *data, size_t len); /* atomic: writes path.tmp then renames */
