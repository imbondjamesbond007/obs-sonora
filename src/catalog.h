/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SONORA's genre choices and modes, mapped onto Epidemic Sound's real genre/mood taxonomy at runtime.
   Nothing is assumed to exist: candidate slugs that the API doesn't list are dropped, and an option with
   no surviving genre or mood falls back to a plain text search. */
#pragma once
#include "api.h"
#include "vibe.h"

enum option_kind {
	OPT_GENRE, /* the 14 "genre" choices */
	OPT_PRESET /* GAMING / CHILL / HORROR / CINEMATIC / FUN modes */
};

struct option_def {
	const char *id;
	const char *label;
	enum option_kind kind;
	bool mood_first; /* for genre choices that are really moods (Suspense, Comedy, ...) */
	const char *genres[8];
	const char *moods[8];
	const char *term; /* text search used when nothing resolves */
	const char *blurb;
	int bpm_max; /* calm choices: keep the tempo down (where the service can filter by BPM), 0 = any */
};

extern const struct option_def sonora_options[];
extern const size_t sonora_option_count;
const struct option_def *option_find(const char *id);

/* A "station": what the next songs are drawn from. Up to 8 query variants are tried in order whenever a
   variant runs dry (e.g. sounds-like tracks -> genre AND mood -> mood only -> genre only -> text search).
   Variants are query-string fragments: genre=, mood=, term=, and ext= (a Spotify track to sound like; MCP only). */
#define STATION_MAX_VARIANTS 8
struct station {
	char kind[16]; /* genre | mood | preset | search | similar | favorites | vibe */
	char *key;     /* option id, mood id, search term or seed track id */
	char *label;   /* shown in the UI */
	char *variants[STATION_MAX_VARIANTS]; /* query-string fragments for /v0/tracks/search */
	int nvariants;
	char *how; /* human-readable: what the API is actually asked for */
	int bpm_min, bpm_max; /* 0 = no limit */
};

void station_free(struct station *s);
void station_copy(struct station *d, const struct station *s);

/* Builds a station for an option / mood / search term using the loaded taxonomy. */
bool station_for_option(struct station *s, const char *option_id, const struct es_tags *genres,
			const struct es_tags *moods);
bool station_for_mood(struct station *s, const char *mood_id, const struct es_tags *moods);
void station_for_search(struct station *s, const char *term);
void station_for_similar(struct station *s, const char *track_id, const char *title);
void station_for_favorites(struct station *s);
bool station_for_vibe(struct station *s, const struct vibe *v, const struct es_tags *genres, const struct es_tags *moods);

/* Full request path for one page of a station variant (partner API). NULL for variants it can't express. */
char *station_page_path(const struct station *s, int variant, bool instrumental, int offset, int limit);

/* Epidemic Sound's MCP server has no genre/mood listing, so SONORA builds the candidates itself (every slug the
   options mention plus Epidemic Sound's mood names) and checks each against the catalog before relying on it. */
void catalog_mcp_candidates(struct es_tags *genres, struct es_tags *moods);
/* Bumped whenever the candidate lists change, so the catalog check runs again. */
#define CATALOG_CANDIDATES_VERSION 2
bool catalog_mood_featured(const char *slug);
char *catalog_slug_name(const char *slug); /* "lo-fi-hip-hop" -> "Lo-fi Hip Hop" */
