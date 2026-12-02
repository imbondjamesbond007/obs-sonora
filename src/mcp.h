/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Epidemic Sound MCP server client. This is how an ordinary Epidemic Sound subscription (Pro, Creator ...) is
   used: the subscriber makes an "MCP server" API key under epidemicsound.com > Account > API keys, and SONORA
   calls the server's tools (SearchRecordings, SearchSimilarToRecording, DownloadRecording) with it.
   Transport: JSON-RPC 2.0 over MCP "Streamable HTTP" (answers come back as JSON or as an event stream). */
#pragma once
#include "api.h"
#include "cJSON.h"
#include "http.h"
#include "plat.h"
#include <stdint.h>

#define ES_MCP_URL "https://www.epidemicsound.com/a/mcp-service/mcp"
#define MCP_PROTOCOL "2025-06-18"

struct mcp {
	plat_mutex_t m;
	http_fn http;
	void *http_ud;
	char *url;
	char *session, *proto; /* Mcp-Session-Id and negotiated protocol version */
	bool ready;
	uint32_t gen; /* bumped by mcp_reset, so a reset during a request isn't undone */
	int next_id;
	void (*log)(int level, const char *msg);
};

void mcp_init(struct mcp *c, http_fn http, void *http_ud, const char *url, void (*log)(int, const char *));
void mcp_free(struct mcp *c);
/* Forget the session (new key, sign-out, or the server dropped it). Thread-safe. */
void mcp_reset(struct mcp *c);

/* Results are HTTP-like statuses: 200 ok, 0 network failure, 401/403 key refused, 404 not found, 429 slow down,
   503 retry later (*retry_after seconds when the server says), other 4xx/5xx errors. *err gets Epidemic Sound's
   own explanation when there is one (malloc'd, may stay NULL). `auth` holds the "Authorization: ..." line. */
int mcp_connect(struct mcp *c, const char *auth, char **err);
int mcp_call(struct mcp *c, const char *auth, const char *tool, const char *args_json, char **result, char **err,
	     int *retry_after);

/* ---- pure helpers (unit-tested) ---- */

/* The JSON-RPC message answering request `id` from a JSON or event-stream body (caller frees), or NULL. */
cJSON *mcp_extract(const char *body, size_t len, const char *content_type, int id);
/* Turns a tools/call answer into a status and the tool's text result. */
int mcp_tool_result(const cJSON *msg, char **result, char **err, int *retry_after);
/* SearchRecordings / SearchSimilarToRecording results. Appends to out. */
bool mcp_parse_recordings(const char *json, struct es_tracks *out, char **end_cursor, bool *has_next);
int mcp_parse_total(const char *json); /* meta.total of a SearchRecordings result, -1 if absent */
/* DownloadRecording result: the signed MP3 link and when it stops working (unix seconds). */
bool mcp_parse_download(const char *json, char **url, int64_t *expires_unix);

/* SearchRecordings arguments for a station variant ("genre=a&genre=b&mood=c&term=x", as built by catalog.c). */
char *mcp_search_args(const char *variant, bool instrumental, int bpm_min, int bpm_max, int first, const char *after);
/* SearchExternalReferences: outside tracks (Spotify) matching an artist or song, to find music that sounds like
   them. Appends up to max ids; returns how many were added. */
char *mcp_extrefs_args(const char *term, int first);
int mcp_parse_extrefs(const char *json, char **ids, int max);
char *mcp_lookup_args(const char *id);
char *mcp_similar_args(const char *id, int first, const char *after);
char *mcp_download_args(const char *id);
/* Args checking whether one genre (taxonomy) or mood slug exists. */
char *mcp_probe_args(const char *slug, bool mood);
/* Epidemic Sound's cover art comes as ".../3000x3000.png" (about 20 MB). The CDN also has ".../300x300.jpg"
   (about 30 KB) and ".../3000x3000.jpg"; these are what SONORA uses. */
#define MCP_COVER "300x300.jpg"
#define MCP_COVER_FALLBACK "3000x3000.jpg"
/* The same cover under another file name ("300x300.jpg"), or NULL if the URL isn't in the known form. */
char *mcp_cover_url(const char *url, const char *file);
/* "lo-fi hip hop" -> "Lo-fi Hip Hop" */
char *mcp_title_case(const char *s);
