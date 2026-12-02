/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Epidemic Sound API data: track/taxonomy/token parsing (pure, no network). */
#pragma once
#include "util.h"
#include <stdbool.h>
#include <stdint.h>

#define ES_API_BASE "https://api.epidemicsound.com"
#define ES_AUTH_URL "https://login.epidemicsound.com/auth/realms/accounts/protocol/openid-connect/auth"
#define ES_TOKEN_URL "https://login.epidemicsound.com/auth/realms/accounts/protocol/openid-connect/token"

struct es_track {
	char *id, *title, *artists, *genre, *mood, *cover;
	int bpm;
	bool vocals;
};

struct es_tracks {
	struct es_track *v;
	size_t n, cap;
};

struct es_tag {
	char *id, *name;
};

struct es_tags {
	struct es_tag *v;
	size_t n, cap;
};

void es_track_free(struct es_track *t);
void es_track_copy(struct es_track *dst, const struct es_track *src); /* dst must be empty/freed */
void es_tracks_push(struct es_tracks *l, const struct es_track *t);   /* deep copy */
void es_tracks_remove(struct es_tracks *l, size_t i);
void es_tracks_clear(struct es_tracks *l);
ptrdiff_t es_tracks_find(const struct es_tracks *l, const char *id);
void es_tags_push(struct es_tags *l, const char *id, const char *name);
void es_tags_clear(struct es_tags *l);
const struct es_tag *es_tags_find(const struct es_tags *l, const char *id_or_slug);

/* {"tracks":[...]} (search/browse/similar/collections) or a bare array. Appends to out. */
bool es_parse_tracks(const char *json, struct es_tracks *out);
/* /v0/tracks/parameters, /v0/genres or /v0/moods. Appends what it finds; next_offset = -1 when there are no more pages. */
bool es_parse_taxonomy(const char *json, struct es_tags *genres, struct es_tags *moods, int *next_offset);
bool es_parse_download(const char *json, char **url, int64_t *expires_unix);
/* OAuth token endpoint response. On an error response returns false and sets *error (malloc'd). */
bool es_parse_token(const char *json, char **access, char **refresh, int *expires_in, int *refresh_expires_in,
		    char **error);

void es_track_json(struct sbuf *b, const struct es_track *t);
void es_tracks_json(struct sbuf *b, const struct es_tracks *l);

/* "Lo-fi Hip Hop" -> "lo-fi-hip-hop" */
char *slugify(const char *name);
