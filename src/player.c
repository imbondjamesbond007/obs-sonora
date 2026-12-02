/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "player.h"
#include "auth.h"
#include "cJSON.h"
#include "catalog.h"
#include "mcp.h"
#include "vibe.h"
#include "plat.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define QCAP 64
#define RECENT 80
#define MP3_CACHE 5
#define HISTORY_MAX 100
#define PREFETCH_SECONDS 25.0
#define TAXONOMY_TTL (7 * 24 * 3600)

/* Which Epidemic Sound service the credentials work with. */
enum { BE_UNKNOWN, BE_PARTNER, BE_MCP };

struct cmd {
	char *name, *arg;
};

struct link {
	char *id, *url;
	int64_t exp;
};

struct mp3c {
	char *id;
	unsigned char *data;
	size_t len;
	uint64_t used;
};

struct player {
	struct player_cfg cfg;
	char *dir;
	struct auth auth;
	struct mcp mcp;
	int be;          /* BE_*: decided on the first request after the key changes */
	uint32_t be_gen; /* bumped when the credentials change */
	struct engine *eng;

	plat_mutex_t m;
	plat_cond_t cv;
	struct cmd q[QCAP];
	int qh, qt;
	bool quit;
	plat_thread_t worker, audio;

	/* status */
	enum player_status status;
	char *message;
	bool offline, signing_in;
	int64_t retry_at; /* unix seconds */
	int backoff;
	bool want_play, paused;

	/* songs */
	struct es_track current;
	bool has_current;
	uint32_t seq;
	struct es_track pending;
	bool has_pending;
	uint32_t pending_tag, next_tag;
	int pending_hist; /* >= 0: came from history at this index; -2: restart of the current song */
	unsigned char *pending_cover;
	size_t pending_cover_len;
	char pending_cover_type[48];

	struct es_tracks history;
	int hist_pos;
	struct es_tracks pool;
	int pool_variant, pool_offset;
	char *pool_cursor; /* MCP paging */
	bool pool_dry;
	struct station station;
	char *recent[RECENT];
	int recent_pos;
	struct es_tracks favorites;
	uint32_t fav_seq;
	struct es_tracks results;
	char *results_query, *results_error;
	bool results_loading;
	uint32_t results_seq;

	/* taxonomy */
	struct es_tags genres, moods, featured_moods;
	int64_t tax_fetched, tax_retry_at;
	uint32_t tax_seq;
	char *tax_source; /* "api" or "mcp" */
	int tax_cv;       /* CATALOG_CANDIDATES_VERSION the check ran with */
	/* MCP: candidate genre/mood slugs being checked against the catalog, one request at a time */
	struct es_tags vg, vm, okg, okm;
	size_t vi;
	bool verifying;
	int64_t verify_retry_at;
	bool cover_small_bad; /* the CDN didn't have the small cover size: go straight to the large one */

	/* the streamer's vibes */
	struct vibes vibes;
	uint32_t vibe_seq;

	/* preferences */
	bool shuffle, instrumental, overlay_on, mini_on;
	int volume;
	bool dirty;

	/* caches */
	struct link *links;
	size_t nlinks, links_cap;
	bool links_dirty;
	struct mp3c mp3[MP3_CACHE];
	uint64_t mp3_clock;

	/* cover */
	unsigned char *cover;
	size_t cover_len;
	char cover_type[48];
	uint32_t cover_seq;

	/* audio progress (written by the audio thread) */
	double pos, dur;
	float levels[ENGINE_BANDS];
};

/* ------------------------------------------------------------------ helpers */

static char *path_in(struct player *p, const char *name)
{
	struct sbuf b = {0};
	sb_printf(&b, "%s/%s", p->dir ? p->dir : ".", name);
	return sb_take(&b);
}

static void set_message(struct player *p, const char *msg) /* lock held */
{
	str_set(&p->message, msg && *msg ? msg : NULL);
}

static void remember_recent(struct player *p, const char *id) /* lock held */
{
	str_set(&p->recent[p->recent_pos], id);
	p->recent_pos = (p->recent_pos + 1) % RECENT;
	p->dirty = true; /* remembered across restarts, so each stream doesn't start with the same songs */
}

static bool is_recent(struct player *p, const char *id) /* lock held */
{
	for (int i = 0; i < RECENT; i++)
		if (p->recent[i] && str_eq(p->recent[i], id))
			return true;
	return false;
}

static uint32_t rnd_u32(void)
{
	uint32_t r = 0;
	plat_random(&r, sizeof r);
	return r;
}

/* ------------------------------------------------------------------ persistence */

static void save_settings(struct player *p) /* lock held */
{
	struct sbuf b = {0};
	sb_puts(&b, "{\"station\":{\"kind\":");
	sb_json_str(&b, p->station.kind);
	sb_puts(&b, ",\"key\":");
	sb_json_str(&b, p->station.key);
	sb_puts(&b, ",\"label\":");
	sb_json_str(&b, p->station.label);
	sb_printf(&b, "},\"shuffle\":%s,\"instrumental\":%s,\"volume\":%d,\"overlay\":%s,\"recent\":[",
		  p->shuffle ? "true" : "false", p->instrumental ? "true" : "false", p->volume, p->overlay_on ? "true" : "false");
	bool first = true;
	for (int k = 0; k < RECENT; k++) { /* oldest first */
		const char *id = p->recent[(p->recent_pos + k) % RECENT];
		if (!id)
			continue;
		if (!first)
			sb_putn(&b, ",", 1);
		first = false;
		sb_json_str(&b, id);
	}
	sb_puts(&b, "]}");
	char *f = path_in(p, "settings.json");
	write_file(f, b.s, b.len);
	free(f);
	sb_free(&b);
	p->dirty = false;
}

static void save_favorites(struct player *p) /* lock held */
{
	struct sbuf b = {0};
	es_tracks_json(&b, &p->favorites);
	char *f = path_in(p, "favorites.json");
	write_file(f, b.s, b.len);
	free(f);
	sb_free(&b);
}

static void save_links(struct player *p) /* lock held */
{
	struct sbuf b = {0};
	int64_t now = unix_now();
	sb_putn(&b, "[", 1);
	bool first = true;
	for (size_t i = 0; i < p->nlinks; i++) {
		if (p->links[i].exp <= now)
			continue;
		if (!first)
			sb_putn(&b, ",", 1);
		first = false;
		sb_puts(&b, "{\"id\":");
		sb_json_str(&b, p->links[i].id);
		sb_puts(&b, ",\"url\":");
		sb_json_str(&b, p->links[i].url);
		sb_printf(&b, ",\"exp\":%lld}", (long long)p->links[i].exp);
	}
	sb_putn(&b, "]", 1);
	char *f = path_in(p, "links.json");
	write_file(f, b.s, b.len);
	free(f);
	sb_free(&b);
	p->links_dirty = false;
}

static void save_taxonomy(struct player *p) /* lock held */
{
	struct sbuf b = {0};
	sb_printf(&b, "{\"fetched\":%lld,\"source\":", (long long)p->tax_fetched);
	sb_json_str(&b, p->tax_source ? p->tax_source : "api");
	sb_printf(&b, ",\"cv\":%d,\"genres\":[", p->tax_cv);
	for (size_t i = 0; i < p->genres.n; i++) {
		sb_puts(&b, i ? ",{\"id\":" : "{\"id\":");
		sb_json_str(&b, p->genres.v[i].id);
		sb_puts(&b, ",\"name\":");
		sb_json_str(&b, p->genres.v[i].name);
		sb_putn(&b, "}", 1);
	}
	sb_puts(&b, "],\"moods\":[");
	for (size_t i = 0; i < p->moods.n; i++) {
		sb_puts(&b, i ? ",{\"id\":" : "{\"id\":");
		sb_json_str(&b, p->moods.v[i].id);
		sb_puts(&b, ",\"name\":");
		sb_json_str(&b, p->moods.v[i].name);
		sb_putn(&b, "}", 1);
	}
	sb_puts(&b, "],\"featuredMoods\":[");
	for (size_t i = 0; i < p->featured_moods.n; i++) {
		if (i)
			sb_putn(&b, ",", 1);
		sb_json_str(&b, p->featured_moods.v[i].id);
	}
	sb_puts(&b, "]}");
	char *f = path_in(p, "taxonomy.json");
	write_file(f, b.s, b.len);
	free(f);
	sb_free(&b);
}

static void save_vibes(struct player *p) /* lock held */
{
	struct sbuf b = {0};
	vibes_json(&b, &p->vibes);
	char *f = path_in(p, "vibes.json");
	write_file(f, b.s, b.len);
	free(f);
	sb_free(&b);
}

static void apply_station(struct player *p, const char *kind, const char *key, const char *label); /* fwd */

static void load_state(struct player *p)
{
	char *f = path_in(p, "settings.json");
	char *s = read_file(f, NULL);
	free(f);
	cJSON *j = s ? cJSON_Parse(s) : NULL;
	free(s);
	p->shuffle = true;
	p->instrumental = true;
	p->volume = 80;
	p->overlay_on = true;
	char *kind = NULL, *key = NULL, *label = NULL;
	if (j) {
		const cJSON *st = cJSON_GetObjectItemCaseSensitive(j, "station");
		const cJSON *v;
		if ((v = cJSON_GetObjectItemCaseSensitive(st, "kind")) && cJSON_IsString(v))
			kind = xstrdup(v->valuestring);
		if ((v = cJSON_GetObjectItemCaseSensitive(st, "key")) && cJSON_IsString(v))
			key = xstrdup(v->valuestring);
		if ((v = cJSON_GetObjectItemCaseSensitive(st, "label")) && cJSON_IsString(v))
			label = xstrdup(v->valuestring);
		if ((v = cJSON_GetObjectItemCaseSensitive(j, "shuffle")) && cJSON_IsBool(v))
			p->shuffle = cJSON_IsTrue(v);
		if ((v = cJSON_GetObjectItemCaseSensitive(j, "instrumental")) && cJSON_IsBool(v))
			p->instrumental = cJSON_IsTrue(v);
		if ((v = cJSON_GetObjectItemCaseSensitive(j, "overlay")) && cJSON_IsBool(v))
			p->overlay_on = cJSON_IsTrue(v);
		if ((v = cJSON_GetObjectItemCaseSensitive(j, "volume")) && cJSON_IsNumber(v))
			p->volume = v->valueint < 0 ? 0 : v->valueint > 100 ? 100 : v->valueint;
		const cJSON *r;
		cJSON_ArrayForEach(r, cJSON_GetObjectItemCaseSensitive(j, "recent"))
		if (cJSON_IsString(r))
			remember_recent(p, r->valuestring);
		cJSON_Delete(j);
	}

	f = path_in(p, "favorites.json");
	s = read_file(f, NULL);
	free(f);
	if (s)
		es_parse_tracks(s, &p->favorites);
	free(s);

	f = path_in(p, "links.json");
	s = read_file(f, NULL);
	free(f);
	cJSON *lj = s ? cJSON_Parse(s) : NULL;
	free(s);
	const cJSON *it;
	int64_t now = unix_now();
	cJSON_ArrayForEach(it, lj)
	{
		const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id"), *url = cJSON_GetObjectItemCaseSensitive(it, "url"),
			    *exp = cJSON_GetObjectItemCaseSensitive(it, "exp");
		if (!cJSON_IsString(id) || !cJSON_IsString(url) || !cJSON_IsNumber(exp) || (int64_t)exp->valuedouble <= now)
			continue;
		if (p->nlinks == p->links_cap) {
			p->links_cap = p->links_cap ? p->links_cap * 2 : 64;
			p->links = realloc(p->links, p->links_cap * sizeof(*p->links));
		}
		p->links[p->nlinks].id = xstrdup(id->valuestring);
		p->links[p->nlinks].url = xstrdup(url->valuestring);
		p->links[p->nlinks].exp = (int64_t)exp->valuedouble;
		p->nlinks++;
	}
	cJSON_Delete(lj);

	f = path_in(p, "taxonomy.json");
	s = read_file(f, NULL);
	free(f);
	cJSON *tj = s ? cJSON_Parse(s) : NULL;
	free(s);
	if (tj) {
		const cJSON *fe = cJSON_GetObjectItemCaseSensitive(tj, "fetched");
		const cJSON *src = cJSON_GetObjectItemCaseSensitive(tj, "source");
		str_set(&p->tax_source, cJSON_IsString(src) ? src->valuestring : "api");
		const cJSON *cv = cJSON_GetObjectItemCaseSensitive(tj, "cv");
		p->tax_cv = cJSON_IsNumber(cv) ? cv->valueint : 0;
		char *again = cJSON_PrintUnformatted(tj);
		es_parse_taxonomy(again, &p->genres, &p->moods, NULL);
		free(again);
		const cJSON *fm;
		cJSON_ArrayForEach(fm, cJSON_GetObjectItemCaseSensitive(tj, "featuredMoods"))
		if (cJSON_IsString(fm))
			es_tags_push(&p->featured_moods, fm->valuestring, fm->valuestring);
		p->tax_fetched = cJSON_IsNumber(fe) ? (int64_t)fe->valuedouble : 0;
		p->tax_seq++;
		cJSON_Delete(tj);
	}

	f = path_in(p, "vibes.json");
	s = read_file(f, NULL);
	free(f);
	if (!s || !vibes_load(&p->vibes, s)) { /* first run: the starter vibes */
		vibes_clear(&p->vibes);
		vibes_seed(&p->vibes);
		save_vibes(p);
	}
	free(s);

	apply_station(p, kind ? kind : "preset", key ? key : "mode-chill", label);
	p->dirty = false;
	free(kind);
	free(key);
	free(label);
}

/* ------------------------------------------------------------------ stations */

/* lock held */
static void reset_pool(struct player *p)
{
	es_tracks_clear(&p->pool);
	p->pool_variant = 0;
	p->pool_offset = -1; /* choose a starting page on the first fetch */
	str_set(&p->pool_cursor, NULL);
	p->pool_dry = false;
}

/* lock held */
static void apply_station(struct player *p, const char *kind, const char *key, const char *label)
{
	struct station s;
	bool ok = false;
	if (str_eq(kind, "genre") || str_eq(kind, "preset"))
		ok = station_for_option(&s, key, &p->genres, &p->moods);
	else if (str_eq(kind, "mood"))
		ok = station_for_mood(&s, key, &p->moods);
	else if (str_eq(kind, "search") && key && *key)
		station_for_search(&s, key), ok = true;
	else if (str_eq(kind, "similar") && key && *key)
		station_for_similar(&s, key, label), ok = true;
	else if (str_eq(kind, "favorites"))
		station_for_favorites(&s), ok = true;
	else if (str_eq(kind, "vibe") && vibes_get(&p->vibes, key))
		ok = station_for_vibe(&s, vibes_get(&p->vibes, key), &p->genres, &p->moods);
	if (!ok)
		ok = station_for_option(&s, "mode-chill", &p->genres, &p->moods);
	if (str_eq(kind, "similar") && label) /* keep the original "Like ..." label */
		str_set(&s.label, label);
	station_free(&p->station);
	p->station = s;
	reset_pool(p);
	p->dirty = true;
}

/* ------------------------------------------------------------------ network */

/* GET on the Epidemic Sound API with auth. Returns HTTP status (0 = network failure, -1 = not signed in). */
static int api_get(struct player *p, const char *path, struct http_resp *r, char **err)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		struct sbuf h = {0};
		sb_puts(&h, "Accept: application/json\r\n");
		if (!auth_headers(&p->auth, &h, err)) {
			sb_free(&h);
			return -1;
		}
		struct sbuf url = {0};
		sb_printf(&url, "%s%s", ES_API_BASE, path);
		memset(r, 0, sizeof(*r));
		bool ok = p->cfg.http(p->cfg.http_ud, "GET", url.s, h.s, NULL, 0, r);
		memset(h.s, 0, h.len);
		sb_free(&h);
		sb_free(&url);
		if (!ok) {
			*err = xstrdup("Can't reach Epidemic Sound. Check your internet connection.");
			return 0;
		}
		if (r->status >= 400 && p->cfg.log) {
			/* the path and Epidemic Sound's answer, never the request headers */
			struct sbuf l = {0};
			sb_printf(&l, "[SONORA] GET %s -> HTTP %d: %.300s", path, r->status, r->body ? r->body : "");
			for (size_t i = 0; i < l.len; i++)
				if (l.s[i] == '\r' || l.s[i] == '\n')
					l.s[i] = ' ';
			p->cfg.log(r->status == 401 || r->status == 403 ? 2 : 1, l.s);
			sb_free(&l);
		}
		if (r->status == 401 && attempt == 0 && auth_mode(&p->auth) == AUTH_CONNECT) {
			http_resp_free(r);
			auth_invalidate_access(&p->auth);
			continue;
		}
		return r->status;
	}
	return 401;
}

/* Epidemic Sound's own explanation from an error response, if it gave one (malloc'd or NULL). */
static char *server_detail(const struct http_resp *r)
{
	if (!r || !r->body || !*r->body)
		return NULL;
	char *out = NULL;
	cJSON *j = cJSON_Parse(r->body);
	if (j) {
		static const char *keys[] = {"message", "error_description", "detail", "title", "error"};
		for (size_t i = 0; i < 5 && !out; i++) {
			const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, keys[i]);
			if (cJSON_IsString(v) && v->valuestring[0])
				out = xstrdup(v->valuestring);
		}
		cJSON_Delete(j);
	} else if (r->len < 200 && !strchr(r->body, '<')) {
		out = xstrdup(r->body);
	}
	if (out && strlen(out) > 160)
		strcpy(out + 157, "...");
	return out;
}

/* A message for the UIs; takes ownership of detail (Epidemic Sound's own words, may be NULL). */
static char *friendly_error(struct player *p, int st, const char *what, char *detail)
{
	struct sbuf b = {0};
	if (st == 401 && auth_mode(&p->auth) == AUTH_APIKEY)
		sb_puts(&b, "Epidemic Sound didn't accept the API key. Make a key at epidemicsound.com > Account > API keys "
			    "and paste it into SONORA's settings (double-click the SONORA source).");
	else if (st == 401)
		sb_puts(&b, "Epidemic Sound didn't accept your sign-in. Sign in again.");
	else if (st == 403)
		sb_printf(&b, "Your Epidemic Sound access doesn't include %s.", what);
	else if (st == 429)
		sb_puts(&b, "Epidemic Sound is limiting requests right now. Retrying shortly.");
	else if (st >= 500)
		sb_puts(&b, "Epidemic Sound is having trouble right now. Retrying shortly.");
	else
		sb_printf(&b, "Epidemic Sound returned an error (%d) for %s.", st, what);
	if (detail && *detail)
		sb_printf(&b, " (Epidemic Sound says: %s)", detail);
	free(detail);
	return sb_take(&b);
}

static char *status_error(struct player *p, int st, const char *what, const struct http_resp *r)
{
	return friendly_error(p, st, what, server_detail(r));
}

/* Decides (once per key) whether the API key is for Epidemic Sound's MCP server (what subscriptions such as Pro
   get) or for the partner API (developer portal). Returns a status like api_get; *be gets BE_PARTNER/BE_MCP. */
static int detect_backend(struct player *p, int *be, char **err)
{
	*be = BE_PARTNER;
	enum auth_mode mode = auth_mode(&p->auth);
	if (mode == AUTH_NONE) {
		*err = xstrdup("Sign in with Epidemic Sound to start the music.");
		return -1;
	}
	if (mode == AUTH_CONNECT)
		return 200;
	plat_mutex_lock(&p->m);
	int cur = p->be;
	uint32_t gen = p->be_gen;
	plat_mutex_unlock(&p->m);
	if (cur != BE_UNKNOWN) {
		*be = cur;
		return 200;
	}
	struct sbuf h = {0};
	if (!auth_key_header(&p->auth, &h)) {
		sb_free(&h);
		*err = xstrdup("Sign in with Epidemic Sound to start the music.");
		return -1;
	}
	char *detail = NULL;
	int st = mcp_connect(&p->mcp, h.s, &detail);
	memset(h.s, 0, h.len);
	sb_free(&h);
	int found;
	if (st == 200) {
		found = BE_MCP;
	} else if (st == 400 || st == 401 || st == 403 || st == 404 || st == 405) {
		/* not an MCP key: it may be a developer-portal key for the partner API */
		found = BE_PARTNER;
		if (p->cfg.log) {
			struct sbuf l = {0};
			sb_printf(&l, "[SONORA] The MCP server didn't take the key (HTTP %d%s%s); trying the partner API.", st,
				  detail ? ": " : "", detail ? detail : "");
			p->cfg.log(1, l.s);
			sb_free(&l);
		}
	} else {
		if (st == 0)
			*err = detail ? detail : xstrdup("Can't reach Epidemic Sound. Check your internet connection.");
		else
			*err = friendly_error(p, st, "connecting", detail);
		return st; /* detail now belongs to *err */
	}
	free(detail);
	plat_mutex_lock(&p->m);
	if (gen == p->be_gen)
		p->be = found;
	plat_mutex_unlock(&p->m);
	*be = found;
	return 200;
}

/* Calls one of the MCP server's tools with the API key. On failure *err gets a message for the UIs. */
static int mcp_tool(struct player *p, const char *tool, const char *args, char **out, char **err, const char *what)
{
	*out = NULL;
	struct sbuf h = {0};
	if (!auth_key_header(&p->auth, &h)) {
		sb_free(&h);
		*err = xstrdup("Sign in with Epidemic Sound to start the music.");
		return -1;
	}
	char *detail = NULL;
	int retry_after = 0;
	int st = mcp_call(&p->mcp, h.s, tool, args, out, &detail, &retry_after);
	memset(h.s, 0, h.len);
	sb_free(&h);
	if (st == 200) {
		free(detail);
		return 200;
	}
	free(*out);
	*out = NULL;
	if (st == 0)
		*err = detail ? detail : xstrdup("Can't reach Epidemic Sound. Check your internet connection.");
	else
		*err = friendly_error(p, st, what, detail);
	if (retry_after > 0) {
		plat_mutex_lock(&p->m);
		int64_t at = unix_now() + (retry_after > 300 ? 300 : retry_after);
		if (at > p->retry_at)
			p->retry_at = at;
		plat_mutex_unlock(&p->m);
	}
	return st;
}

/* lock held: use these genre/mood lists and rebuild the station from them */
static void set_taxonomy(struct player *p, struct es_tags *g, struct es_tags *m, struct es_tags *fm, const char *src)
{
	es_tags_clear(&p->genres);
	es_tags_clear(&p->moods);
	es_tags_clear(&p->featured_moods);
	p->genres = *g;
	p->moods = *m;
	p->featured_moods = *fm;
	memset(g, 0, sizeof(*g));
	memset(m, 0, sizeof(*m));
	memset(fm, 0, sizeof(*fm));
	str_set(&p->tax_source, src);
	p->tax_seq++;
	char *k = xstrdup(p->station.kind), *key = xstrdup(p->station.key), *label = xstrdup(p->station.label);
	bool dirty = p->dirty;
	apply_station(p, k, key, label);
	p->dirty = dirty;
	free(k);
	free(key);
	free(label);
}

static void featured_of(const struct es_tags *moods, struct es_tags *fm)
{
	for (size_t i = 0; i < moods->n; i++)
		if (catalog_mood_featured(moods->v[i].id))
			es_tags_push(fm, moods->v[i].id, moods->v[i].name);
}

/* MCP has no genre/mood listing: start with every candidate slug (so stations work at once) and check them one
   by one in the background (verify_step); the ones the catalog doesn't answer to are dropped. lock NOT held. */
static void start_mcp_taxonomy(struct player *p)
{
	plat_mutex_lock(&p->m);
	es_tags_clear(&p->vg);
	es_tags_clear(&p->vm);
	es_tags_clear(&p->okg);
	es_tags_clear(&p->okm);
	catalog_mcp_candidates(&p->vg, &p->vm);
	p->vi = 0;
	p->verifying = true;
	p->verify_retry_at = 0;
	if (!str_eq(p->tax_source, "mcp") || !p->genres.n || p->tax_cv != CATALOG_CANDIDATES_VERSION) {
		struct es_tags g = {0}, m = {0}, fm = {0};
		for (size_t i = 0; i < p->vg.n; i++)
			es_tags_push(&g, p->vg.v[i].id, p->vg.v[i].name);
		for (size_t i = 0; i < p->vm.n; i++)
			es_tags_push(&m, p->vm.v[i].id, p->vm.v[i].name);
		featured_of(&m, &fm);
		set_taxonomy(p, &g, &m, &fm, "mcp");
	}
	p->tax_fetched = unix_now(); /* checked or not, don't start over until the TTL */
	plat_mutex_unlock(&p->m);
}

/* Checks one candidate slug. Returns true if it made a request. lock NOT held. */
static bool verify_step(struct player *p)
{
	plat_mutex_lock(&p->m);
	if (!p->verifying || p->be != BE_MCP || unix_now() < p->verify_retry_at) {
		plat_mutex_unlock(&p->m);
		return false;
	}
	size_t total = p->vg.n + p->vm.n;
	if (p->vi >= total) {
		struct es_tags fm = {0};
		featured_of(&p->okm, &fm);
		size_t ng = p->okg.n, nm = p->okm.n;
		set_taxonomy(p, &p->okg, &p->okm, &fm, "mcp");
		p->tax_fetched = unix_now();
		p->tax_cv = CATALOG_CANDIDATES_VERSION;
		p->verifying = false;
		save_taxonomy(p);
		plat_mutex_unlock(&p->m);
		if (p->cfg.log) {
			char l[160];
			snprintf(l, sizeof l, "[SONORA] Epidemic Sound catalog check: %u of %u genres and %u of %u moods available.",
				 (unsigned)ng, (unsigned)p->vg.n, (unsigned)nm, (unsigned)p->vm.n);
			p->cfg.log(0, l);
		}
		return false;
	}
	bool mood = p->vi >= p->vg.n;
	const struct es_tag *t = mood ? &p->vm.v[p->vi - p->vg.n] : &p->vg.v[p->vi];
	char *slug = xstrdup(t->id), *name = xstrdup(t->name);
	plat_mutex_unlock(&p->m);

	char *args = mcp_probe_args(slug, mood), *out = NULL, *err = NULL;
	int st = mcp_tool(p, "SearchRecordings", args, &out, &err, "the catalog check");
	free(args);
	plat_mutex_lock(&p->m);
	if (st == 200 || st == 400) { /* 400: the server refused this slug */
		if (st == 200 && mcp_parse_total(out) > 0)
			es_tags_push(mood ? &p->okm : &p->okg, slug, name);
		p->vi++;
	} else {
		p->verify_retry_at = unix_now() + (st == 429 ? 120 : 60);
	}
	plat_mutex_unlock(&p->m);
	free(out);
	free(err);
	free(slug);
	free(name);
	return true;
}

static void load_taxonomy(struct player *p, int be)
{
	if (be == BE_MCP) {
		start_mcp_taxonomy(p);
		return;
	}
	struct es_tags g = {0}, m = {0}, fm = {0};
	struct http_resp r;
	char *err = NULL;
	int st = api_get(p, "/v0/tracks/parameters", &r, &err);
	if (st == 200)
		es_parse_taxonomy(r.body, &g, &m, NULL);
	http_resp_free(&r);
	free(err);
	err = NULL;
	/* the combined endpoint may be capped; page through the lists if it came back short */
	for (int pass = 0; pass < 2; pass++) {
		struct es_tags *dst = pass == 0 ? &g : &m;
		if (dst->n >= (pass == 0 ? 30u : 20u))
			continue;
		int off = 0;
		for (int page = 0; page < 40 && off >= 0; page++) {
			char path[96];
			snprintf(path, sizeof path, "/v0/%s?limit=20&offset=%d", pass == 0 ? "genres" : "moods", off);
			st = api_get(p, path, &r, &err);
			int next = -1;
			if (st == 200)
				es_parse_taxonomy(r.body, pass == 0 ? &g : NULL, pass == 1 ? &m : NULL, &next);
			http_resp_free(&r);
			free(err);
			err = NULL;
			if (st != 200)
				break;
			off = next;
		}
	}
	st = api_get(p, "/v0/moods?type=featured&limit=20", &r, &err);
	if (st == 200)
		es_parse_taxonomy(r.body, NULL, &fm, NULL);
	http_resp_free(&r);
	free(err);

	plat_mutex_lock(&p->m);
	if (g.n || m.n) {
		/* re-resolves the station now that real genre/mood ids are known */
		set_taxonomy(p, &g, &m, &fm, "api");
		p->tax_fetched = unix_now();
		save_taxonomy(p);
	} else {
		es_tags_clear(&g);
		es_tags_clear(&m);
		es_tags_clear(&fm);
		p->tax_retry_at = unix_now() + 120;
	}
	plat_mutex_unlock(&p->m);
}

/* One page of a station variant from whichever service the credentials work with. lock NOT held. */
static int fetch_page(struct player *p, int be, const struct station *s, int variant, bool instrumental, int offset,
		      const char *cursor, struct es_tracks *page, char **next_cursor, bool *more, char **err)
{
	*more = false;
	*next_cursor = NULL;
	bool similar = str_eq(s->kind, "similar");
	if (be == BE_MCP) {
		/* "sounds like": only the closest dozen per matched track, then the next track */
		bool ext = !similar && strncmp(s->variants[variant], "ext=", 4) == 0;
		char *args = similar ? mcp_similar_args(s->key, 50, cursor)
				     : mcp_search_args(s->variants[variant], instrumental, s->bpm_min, s->bpm_max, ext ? 12 : 50, cursor);
		char *out = NULL;
		int st = mcp_tool(p, similar ? "SearchSimilarToRecording" : "SearchRecordings", args, &out, err, "this search");
		free(args);
		if (st == 200 && !mcp_parse_recordings(out, page, next_cursor, more)) {
			st = 502;
			*err = xstrdup("Epidemic Sound sent an unexpected answer to a search.");
		}
		free(out);
		if (ext) { /* don't page deeper into weaker matches */
			*more = false;
			free(*next_cursor);
			*next_cursor = NULL;
		}
		if (st == 200 && similar && instrumental) { /* similar songs can't be filtered by the server */
			size_t inst = 0;
			for (size_t i = 0; i < page->n; i++)
				inst += !page->v[i].vocals;
			if (inst)
				for (size_t i = page->n; i-- > 0;)
					if (page->v[i].vocals)
						es_tracks_remove(page, i);
		}
		return st;
	}
	char *path = station_page_path(s, variant, instrumental, offset, 50);
	if (!path) /* e.g. "sounds like", which only Epidemic Sound's MCP server can do: skip to the next variant */
		return 400;
	struct http_resp r;
	int st = api_get(p, path, &r, err);
	free(path);
	if (st == 200) {
		es_parse_tracks(r.body, page);
		*more = page->n > 0;
	} else if (st > 0 && !*err) {
		*err = status_error(p, st, "this search", &r);
	}
	http_resp_free(&r);
	return st;
}

/* Fills the pool from the station. Returns false with *err on failure. lock NOT held. */
static bool fill_pool(struct player *p, char **err, int *status)
{
	*status = 200;
	plat_mutex_lock(&p->m);
	struct station s;
	station_copy(&s, &p->station);
	bool instrumental = p->instrumental, shuffle = p->shuffle;
	if (str_eq(s.kind, "favorites")) {
		for (size_t i = 0; i < p->favorites.n; i++)
			if (!is_recent(p, p->favorites.v[i].id))
				es_tracks_push(&p->pool, &p->favorites.v[i]);
		if (!p->pool.n)
			for (size_t i = 0; i < p->favorites.n; i++)
				es_tracks_push(&p->pool, &p->favorites.v[i]);
		bool ok = p->pool.n > 0;
		plat_mutex_unlock(&p->m);
		station_free(&s);
		if (!ok)
			*err = xstrdup("No favourites yet. Press the heart on a song you like.");
		return ok;
	}
	int variant = p->pool_variant, offset = p->pool_offset;
	char *cursor = xstrdup(p->pool_cursor);
	bool dry = p->pool_dry;
	plat_mutex_unlock(&p->m);

	int be = BE_PARTNER;
	int st0 = detect_backend(p, &be, err);
	if (st0 != 200) {
		*status = st0;
		station_free(&s);
		free(cursor);
		return false;
	}
	bool similar = str_eq(s.kind, "similar");
	bool got = false;
	for (int tries = 0; tries < 8 && !got; tries++) {
		if (similar && dry)
			break;
		if (!similar && variant >= s.nvariants) {
			if (dry)
				break;
			/* everything used up: start over, allowing repeats */
			variant = 0;
			offset = 0;
			str_set(&cursor, NULL);
			dry = true;
			plat_mutex_lock(&p->m);
			for (int i = 0; i < RECENT; i++) {
				free(p->recent[i]);
				p->recent[i] = NULL;
			}
			p->dirty = true;
			plat_mutex_unlock(&p->m);
		}
		if (offset < 0)
			offset = shuffle ? (int)(rnd_u32() % 4) * 50 : 0;
		struct es_tracks page = {0};
		char *next = NULL;
		bool more = false;
		int st = fetch_page(p, be, &s, variant, instrumental, offset, cursor, &page, &next, &more, err);
		if (st != 200) {
			*status = st;
			es_tracks_clear(&page);
			free(next);
			if (st == 400 || st == 404) { /* this variant isn't valid: try the next one */
				free(*err);
				*err = NULL;
				variant++;
				offset = 0;
				str_set(&cursor, NULL);
				if (similar)
					dry = true;
				continue;
			}
			station_free(&s);
			free(cursor);
			return false;
		}
		*status = 200;
		plat_mutex_lock(&p->m);
		for (size_t i = 0; i < page.n; i++)
			if (!is_recent(p, page.v[i].id) && es_tracks_find(&p->pool, page.v[i].id) < 0 &&
			    (!p->has_current || !str_eq(p->current.id, page.v[i].id)))
				es_tracks_push(&p->pool, &page.v[i]);
		got = p->pool.n > 0;
		plat_mutex_unlock(&p->m);
		if (be == BE_MCP) {
			/* cursor paging: follow endCursor, then move on to the next variant */
			if (page.n && more) {
				free(cursor);
				cursor = next;
				next = NULL;
			} else if (similar) {
				dry = true;
			} else {
				variant++;
				str_set(&cursor, NULL);
			}
		} else if (similar) {
			dry = true;
		} else if (page.n == 0) {
			if (offset > 0)
				offset = 0; /* random page past the end: go back to the first page */
			else
				variant++, offset = 0;
		} else {
			offset += 50;
		}
		free(next);
		es_tracks_clear(&page);
	}
	plat_mutex_lock(&p->m);
	p->pool_variant = variant;
	p->pool_offset = offset;
	free(p->pool_cursor);
	p->pool_cursor = cursor;
	p->pool_dry = dry;
	plat_mutex_unlock(&p->m);
	station_free(&s);
	if (!got && !*err)
		*err = xstrdup("No songs found for this choice. Try another genre or mood.");
	return got;
}

static const char *link_get(struct player *p, const char *id) /* lock held */
{
	int64_t now = unix_now();
	for (size_t i = 0; i < p->nlinks; i++)
		if (str_eq(p->links[i].id, id) && p->links[i].exp > now + 60)
			return p->links[i].url;
	return NULL;
}

static void link_put(struct player *p, const char *id, const char *url, int64_t exp) /* lock held */
{
	for (size_t i = 0; i < p->nlinks; i++)
		if (str_eq(p->links[i].id, id)) {
			str_set(&p->links[i].url, url);
			p->links[i].exp = exp;
			p->links_dirty = true;
			return;
		}
	if (p->nlinks == p->links_cap) {
		p->links_cap = p->links_cap ? p->links_cap * 2 : 64;
		p->links = realloc(p->links, p->links_cap * sizeof(*p->links));
	}
	p->links[p->nlinks].id = xstrdup(id);
	p->links[p->nlinks].url = xstrdup(url);
	p->links[p->nlinks].exp = exp;
	p->nlinks++;
	p->links_dirty = true;
}

static unsigned char *mp3_get(struct player *p, const char *id, size_t *len) /* lock held; returns a copy */
{
	for (int i = 0; i < MP3_CACHE; i++)
		if (p->mp3[i].id && str_eq(p->mp3[i].id, id)) {
			unsigned char *c = malloc(p->mp3[i].len);
			if (!c)
				return NULL;
			memcpy(c, p->mp3[i].data, p->mp3[i].len);
			*len = p->mp3[i].len;
			p->mp3[i].used = ++p->mp3_clock;
			return c;
		}
	return NULL;
}

static void mp3_put(struct player *p, const char *id, const unsigned char *d, size_t len) /* lock held */
{
	int slot = 0;
	for (int i = 0; i < MP3_CACHE; i++) {
		if (!p->mp3[i].id) {
			slot = i;
			break;
		}
		if (p->mp3[i].used < p->mp3[slot].used)
			slot = i;
	}
	free(p->mp3[slot].id);
	free(p->mp3[slot].data);
	p->mp3[slot].id = xstrdup(id);
	p->mp3[slot].data = malloc(len);
	if (p->mp3[slot].data)
		memcpy(p->mp3[slot].data, d, len);
	p->mp3[slot].len = len;
	p->mp3[slot].used = ++p->mp3_clock;
}

/* Downloads (or reuses) a song and its cover, then queues it. lock NOT held. */
static bool load_track(struct player *p, const struct es_track *t, enum queue_mode mode, int hist, char **err,
		       int *status)
{
	*status = 200;
	size_t len = 0;
	plat_mutex_lock(&p->m);
	unsigned char *data = mp3_get(p, t->id, &len);
	char *url = xstrdup(link_get(p, t->id));
	plat_mutex_unlock(&p->m);

	int be = BE_PARTNER;
	if (!data && !url) {
		int st = detect_backend(p, &be, err);
		if (st != 200) {
			*status = st;
			return false;
		}
	}
	if (!data) {
		if (!url && be == BE_MCP) {
			char *args = mcp_download_args(t->id), *out = NULL;
			int st = mcp_tool(p, "DownloadRecording", args, &out, err, "this song's download");
			free(args);
			int64_t exp = 0;
			if (st == 200 && !mcp_parse_download(out, &url, &exp)) {
				st = 502;
				*err = xstrdup("Epidemic Sound sent an unexpected answer for this song's download.");
			}
			free(out);
			if (st != 200) {
				*status = st;
				return false;
			}
			plat_mutex_lock(&p->m);
			link_put(p, t->id, url, exp);
			plat_mutex_unlock(&p->m);
		} else if (!url) {
			struct sbuf path = {0};
			sb_puts(&path, "/v0/tracks/");
			sb_urlenc(&path, t->id);
			sb_puts(&path, "/download?format=mp3&quality=normal");
			struct http_resp r;
			int st = api_get(p, path.s, &r, err);
			sb_free(&path);
			int64_t exp = 0;
			if (st != 200 || !es_parse_download(r.body, &url, &exp)) {
				*status = st;
				if (st > 0 && !*err)
					*err = status_error(p, st, "this song's download", &r);
				http_resp_free(&r);
				return false;
			}
			http_resp_free(&r);
			plat_mutex_lock(&p->m);
			link_put(p, t->id, url, exp);
			plat_mutex_unlock(&p->m);
		}
		struct http_resp r = {0};
		bool ok = p->cfg.http(p->cfg.http_ud, "GET", url, NULL, NULL, 0, &r);
		if (!ok || r.status != 200 || r.len < 1024) {
			*status = ok ? r.status : 0;
			*err = xstrdup(ok ? "The song download failed." : "Can't reach Epidemic Sound. Check your internet connection.");
			if (ok && (r.status == 403 || r.status == 410)) { /* link expired early: forget it */
				plat_mutex_lock(&p->m);
				link_put(p, t->id, url, 0);
				plat_mutex_unlock(&p->m);
			}
			http_resp_free(&r);
			free(url);
			return false;
		}
		data = (unsigned char *)r.body;
		len = r.len;
		r.body = NULL;
		http_resp_free(&r);
		plat_mutex_lock(&p->m);
		mp3_put(p, t->id, data, len);
		plat_mutex_unlock(&p->m);
	}
	free(url);

	/* cover art (optional) */
	unsigned char *cover = NULL;
	size_t cover_len = 0;
	char ctype[48] = "image/jpeg";
	if (t->cover && *t->cover) {
		/* MCP covers are the CDN's 300x300 JPEG; if that size is ever missing, use the large JPEG instead */
		char *alt = mcp_cover_url(t->cover, MCP_COVER_FALLBACK);
		if (alt && str_eq(alt, t->cover))
			str_set(&alt, NULL);
		plat_mutex_lock(&p->m);
		bool skip_small = p->cover_small_bad && alt && strstr(t->cover, "/" MCP_COVER);
		plat_mutex_unlock(&p->m);
		for (int pass = skip_small ? 1 : 0; pass < 2 && !cover; pass++) {
			const char *u = pass == 0 ? t->cover : alt;
			if (!u)
				break;
			struct http_resp r = {0};
			bool ok = p->cfg.http(p->cfg.http_ud, "GET", u, NULL, NULL, 0, &r);
			if (ok && r.status == 200 && r.len > 0 && (!r.content_type || !strncmp(r.content_type, "image/", 6))) {
				cover = (unsigned char *)r.body;
				cover_len = r.len;
				r.body = NULL;
				if (r.content_type)
					snprintf(ctype, sizeof ctype, "%s", r.content_type);
			} else if (pass == 0 && ok && r.status >= 400 && r.status < 500 && strstr(t->cover, "/" MCP_COVER)) {
				plat_mutex_lock(&p->m);
				p->cover_small_bad = true;
				plat_mutex_unlock(&p->m);
			}
			http_resp_free(&r);
		}
		free(alt);
	}

	plat_mutex_lock(&p->m);
	uint32_t tag = ++p->next_tag;
	es_track_free(&p->pending);
	es_track_copy(&p->pending, t);
	p->has_pending = true;
	p->pending_tag = tag;
	p->pending_hist = hist;
	free(p->pending_cover);
	p->pending_cover = cover;
	p->pending_cover_len = cover_len;
	snprintf(p->pending_cover_type, sizeof p->pending_cover_type, "%s", ctype);
	plat_mutex_unlock(&p->m);

	if (!engine_queue(p->eng, data, len, tag, mode)) {
		plat_mutex_lock(&p->m);
		if (p->pending_tag == tag) {
			p->has_pending = false;
			es_track_free(&p->pending);
		}
		plat_mutex_unlock(&p->m);
		*err = xstrdup("That song's audio couldn't be read. Skipping it.");
		*status = 415;
		return false;
	}
	return true;
}

/* Picks the next song (forward in history, else from the pool). lock NOT held. */
static bool next_candidate(struct player *p, struct es_track *out, int *hist, char **err, int *status)
{
	*status = 200;
	plat_mutex_lock(&p->m);
	if (p->hist_pos + 1 < (int)p->history.n) {
		es_track_copy(out, &p->history.v[p->hist_pos + 1]);
		*hist = p->hist_pos + 1;
		plat_mutex_unlock(&p->m);
		return true;
	}
	bool need = p->pool.n == 0;
	plat_mutex_unlock(&p->m);
	if (need && !fill_pool(p, err, status))
		return false;
	plat_mutex_lock(&p->m);
	if (!p->pool.n) {
		plat_mutex_unlock(&p->m);
		if (!*err)
			*err = xstrdup("No songs found for this choice.");
		return false;
	}
	size_t i = p->shuffle ? rnd_u32() % p->pool.n : 0;
	es_track_copy(out, &p->pool.v[i]);
	es_tracks_remove(&p->pool, i);
	*hist = -1;
	plat_mutex_unlock(&p->m);
	return true;
}

static void note_failure(struct player *p, const char *err, int status)
{
	plat_mutex_lock(&p->m);
	set_message(p, err);
	if (status == -1) {
		p->status = ST_SIGNIN;
	} else if (status == 401) {
		/* credentials refused: retrying can't help, wait for a new key / sign-in or an explicit Play */
		p->want_play = false;
		if (!p->has_current)
			p->status = ST_ERROR;
	} else if (status == 0 || status == 429 || status >= 500) {
		p->offline = status == 0;
		p->backoff = p->backoff ? (p->backoff * 2 > 60 ? 60 : p->backoff * 2) : 2;
		p->retry_at = unix_now() + p->backoff;
		if (!p->has_current)
			p->status = ST_ERROR;
	} else {
		p->retry_at = unix_now() + 3;
		if (!p->has_current)
			p->status = ST_ERROR;
	}
	plat_mutex_unlock(&p->m);
}

static void note_success(struct player *p)
{
	plat_mutex_lock(&p->m);
	p->offline = false;
	p->backoff = 0;
	p->retry_at = 0;
	set_message(p, NULL);
	plat_mutex_unlock(&p->m);
}

/* Queue the next song. Up to 3 songs are skipped if they individually fail. */
static void advance(struct player *p, enum queue_mode mode)
{
	for (int attempt = 0; attempt < 3; attempt++) {
		struct es_track t = {0};
		int hist = -1, status = 200;
		char *err = NULL;
		plat_mutex_lock(&p->m);
		if (!p->has_current && p->status != ST_PAUSED)
			p->status = ST_LOADING;
		plat_mutex_unlock(&p->m);
		if (!next_candidate(p, &t, &hist, &err, &status)) {
			note_failure(p, err, status);
			free(err);
			return;
		}
		bool ok = load_track(p, &t, mode, hist, &err, &status);
		if (ok) {
			note_success(p);
			es_track_free(&t);
			return;
		}
		plat_mutex_lock(&p->m);
		remember_recent(p, t.id); /* don't pick it again soon */
		plat_mutex_unlock(&p->m);
		es_track_free(&t);
		bool per_song = status == 403 || status == 404 || status == 415;
		if (!per_song) {
			note_failure(p, err, status);
			free(err);
			return;
		}
		free(err);
	}
	note_failure(p, "Several songs in a row couldn't be played. Try another genre or mood.", 403);
}

/* ------------------------------------------------------------------ audio thread callbacks */

static void on_started(struct player *p, uint32_t tag)
{
	plat_mutex_lock(&p->m);
	if (!p->has_pending || p->pending_tag != tag) {
		plat_mutex_unlock(&p->m);
		return;
	}
	bool restart = p->pending_hist == -2;
	if (!restart) {
		if (p->pending_hist >= 0 && p->pending_hist < (int)p->history.n) {
			p->hist_pos = p->pending_hist;
		} else {
			while ((int)p->history.n > p->hist_pos + 1 && p->history.n > 0)
				es_tracks_remove(&p->history, p->history.n - 1);
			es_tracks_push(&p->history, &p->pending);
			while (p->history.n > HISTORY_MAX)
				es_tracks_remove(&p->history, 0);
			p->hist_pos = (int)p->history.n - 1;
		}
	}
	es_track_free(&p->current);
	p->current = p->pending;
	memset(&p->pending, 0, sizeof(p->pending));
	p->has_current = true;
	p->has_pending = false;
	free(p->cover);
	p->cover = p->pending_cover;
	p->cover_len = p->pending_cover_len;
	memcpy(p->cover_type, p->pending_cover_type, sizeof p->cover_type);
	p->pending_cover = NULL;
	p->pending_cover_len = 0;
	p->cover_seq++;
	p->seq++;
	remember_recent(p, p->current.id);
	if (p->status != ST_PAUSED)
		p->status = ST_PLAYING;
	plat_cond_broadcast(&p->cv);
	plat_mutex_unlock(&p->m);
}

static void on_ended(struct player *p)
{
	plat_mutex_lock(&p->m);
	if (p->want_play && !p->paused)
		p->status = ST_LOADING;
	plat_cond_broadcast(&p->cv); /* the worker queues the next song */
	plat_mutex_unlock(&p->m);
}

static void *audio_main(void *arg)
{
	struct player *p = arg;
	float L[1024], R[1024];
	uint64_t base = 0, frames = 0;
	uint32_t rate = 0;
	bool running = false;
	for (;;) {
		plat_mutex_lock(&p->m);
		bool quit = p->quit;
		plat_mutex_unlock(&p->m);
		if (quit)
			break;
		uint32_t r = 0;
		struct engine_events ev;
		uint32_t n = engine_render(p->eng, L, R, 1024, &r, &ev);
		if (ev.started_tag)
			on_started(p, ev.started_tag);
		if (ev.ended)
			on_ended(p);
		double pos, dur;
		float lv[ENGINE_BANDS];
		engine_progress(p->eng, &pos, &dur, NULL);
		engine_levels(p->eng, lv);
		plat_mutex_lock(&p->m);
		p->pos = pos;
		p->dur = dur;
		memcpy(p->levels, lv, sizeof lv);
		plat_mutex_unlock(&p->m);
		if (n == 0) {
			running = false;
			plat_sleep_ms(15);
			continue;
		}
		uint64_t now = p->cfg.now_ns();
		if (!running || r != rate) {
			base = now + 40000000ULL;
			frames = 0;
			rate = r;
			running = true;
		}
		uint64_t ts = base + frames * 1000000000ULL / rate;
		if (ts + 200000000ULL < now) { /* fell behind (system hiccup): resync */
			base = now + 40000000ULL;
			frames = 0;
			ts = base;
		}
		if (p->cfg.output)
			p->cfg.output(p->cfg.output_ud, L, R, n, r, ts);
		frames += n;
		uint64_t end = base + frames * 1000000000ULL / rate;
		if (end > now + 120000000ULL) {
			uint64_t sleep_ns = end - now - 80000000ULL;
			plat_sleep_ms((uint32_t)(sleep_ns / 1000000ULL));
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ commands */

static void select_station(struct player *p, const char *kind, const char *key, const char *label)
{
	plat_mutex_lock(&p->m);
	apply_station(p, kind, key, label);
	p->want_play = true;
	p->paused = false;
	plat_mutex_unlock(&p->m);
	engine_set_paused(p->eng, false);
	engine_clear_queued(p->eng);
	plat_mutex_lock(&p->m);
	p->has_pending = false;
	plat_mutex_unlock(&p->m);
	advance(p, QUEUE_NOW);
}

static void toggle_fav(struct player *p, const char *id)
{
	plat_mutex_lock(&p->m);
	const struct es_track *t = NULL;
	if (!id && p->has_current)
		t = &p->current;
	else if (id) {
		ptrdiff_t i;
		if (p->has_current && str_eq(p->current.id, id))
			t = &p->current;
		else if ((i = es_tracks_find(&p->results, id)) >= 0)
			t = &p->results.v[i];
		else if ((i = es_tracks_find(&p->history, id)) >= 0)
			t = &p->history.v[i];
		else if ((i = es_tracks_find(&p->favorites, id)) >= 0)
			t = &p->favorites.v[i];
	}
	if (t) {
		ptrdiff_t at = es_tracks_find(&p->favorites, t->id);
		if (at >= 0)
			es_tracks_remove(&p->favorites, (size_t)at);
		else
			es_tracks_push(&p->favorites, t);
		p->fav_seq++;
		save_favorites(p);
	}
	plat_mutex_unlock(&p->m);
}

static void cycle_genre(struct player *p, int dir)
{
	plat_mutex_lock(&p->m);
	int cur = -1, n = 0;
	int idx[32];
	for (size_t i = 0; i < sonora_option_count; i++)
		if (sonora_options[i].kind == OPT_GENRE) {
			if (str_eq(p->station.key, sonora_options[i].id))
				cur = n;
			idx[n++] = (int)i;
		}
	plat_mutex_unlock(&p->m);
	int next = cur < 0 ? (dir > 0 ? 0 : n - 1) : (cur + dir + n) % n;
	select_station(p, "genre", sonora_options[idx[next]].id, NULL);
}

static void random_genre(struct player *p)
{
	plat_mutex_lock(&p->m);
	int n = 0, idx[32];
	for (size_t i = 0; i < sonora_option_count; i++)
		if (sonora_options[i].kind == OPT_GENRE && !str_eq(p->station.key, sonora_options[i].id))
			idx[n++] = (int)i;
	plat_mutex_unlock(&p->m);
	select_station(p, "genre", sonora_options[idx[rnd_u32() % (uint32_t)n]].id, NULL);
}

static void play_specific(struct player *p, const char *id)
{
	struct es_track t = {0};
	bool found = false;
	plat_mutex_lock(&p->m);
	const struct es_tracks *lists[] = {&p->results, &p->favorites, &p->history, &p->pool};
	for (int k = 0; k < 4 && !found; k++) {
		ptrdiff_t i = es_tracks_find(lists[k], id);
		if (i >= 0) {
			es_track_copy(&t, &lists[k]->v[i]);
			found = true;
		}
	}
	plat_mutex_unlock(&p->m);
	char *err = NULL;
	int status = 200;
	if (!found) {
		int be = BE_PARTNER;
		int st = detect_backend(p, &be, &err);
		struct es_tracks l = {0};
		if (st == 200 && be == BE_MCP) {
			char *args = mcp_lookup_args(id), *out = NULL;
			st = mcp_tool(p, "SearchRecordings", args, &out, &err, "this song");
			free(args);
			if (st == 200 && mcp_parse_recordings(out, &l, NULL, NULL) && l.n) {
				es_track_copy(&t, &l.v[0]);
				found = true;
			}
			free(out);
		} else if (st == 200) {
			struct sbuf path = {0};
			sb_puts(&path, "/v0/tracks/metadata?trackId=");
			sb_urlenc(&path, id);
			struct http_resp r;
			st = api_get(p, path.s, &r, &err);
			sb_free(&path);
			if (st == 200 && es_parse_tracks(r.body, &l) && l.n) {
				es_track_copy(&t, &l.v[0]);
				found = true;
			}
			http_resp_free(&r);
		}
		es_tracks_clear(&l);
		if (!found) {
			note_failure(p, err ? err : "That song couldn't be found.", st);
			free(err);
			return;
		}
	}
	plat_mutex_lock(&p->m);
	p->want_play = true;
	p->paused = false;
	plat_mutex_unlock(&p->m);
	engine_set_paused(p->eng, false);
	if (load_track(p, &t, QUEUE_NOW, -1, &err, &status))
		note_success(p);
	else
		note_failure(p, err, status);
	free(err);
	es_track_free(&t);
}

static void find_tracks(struct player *p, const char *term)
{
	plat_mutex_lock(&p->m);
	str_set(&p->results_query, term);
	p->results_loading = true;
	str_set(&p->results_error, NULL);
	p->results_seq++;
	bool instrumental = p->instrumental;
	plat_mutex_unlock(&p->m);
	char *err = NULL;
	struct es_tracks l = {0};
	int be = BE_PARTNER;
	int st = detect_backend(p, &be, &err);
	if (st == 200 && be == BE_MCP) {
		struct sbuf v = {0};
		sb_puts(&v, "term=");
		sb_urlenc(&v, term);
		char *args = mcp_search_args(v.s, instrumental, 0, 0, 30, NULL), *out = NULL;
		sb_free(&v);
		st = mcp_tool(p, "SearchRecordings", args, &out, &err, "search");
		free(args);
		if (st == 200 && !mcp_parse_recordings(out, &l, NULL, NULL))
			err = xstrdup("Epidemic Sound sent an unexpected answer to the search.");
		free(out);
	} else if (st == 200) {
		struct sbuf path = {0};
		sb_puts(&path, "/v0/tracks/search?term=");
		sb_urlenc(&path, term);
		sb_puts(&path, "&limit=30&sort=Relevance&order=desc");
		if (instrumental)
			sb_puts(&path, "&vocalType=NONE");
		struct http_resp r;
		st = api_get(p, path.s, &r, &err);
		sb_free(&path);
		if (st == 200)
			es_parse_tracks(r.body, &l);
		else if (!err)
			err = status_error(p, st, "search", &r);
		http_resp_free(&r);
	}
	plat_mutex_lock(&p->m);
	if (str_eq(p->results_query, term)) {
		es_tracks_clear(&p->results);
		p->results = l;
		p->results_loading = false;
		str_set(&p->results_error, err);
		p->results_seq++;
	} else {
		es_tracks_clear(&l);
	}
	plat_mutex_unlock(&p->m);
	free(err);
}

/* Finds outside tracks (Spotify) for a vibe's "sounds like" text, so Epidemic Sound can match its own music to
   them. Only Epidemic Sound's MCP server can do this. lock NOT held; v is the caller's copy. */
static void match_like(struct player *p, struct vibe *v)
{
	if (!vibe_needs_match(v))
		return;
	int be = BE_PARTNER;
	char *err = NULL;
	int st = detect_backend(p, &be, &err);
	free(err);
	if (st != 200 || be != BE_MCP)
		return;
	/* up to 3 comma-separated artists or songs, sharing the slots */
	char *parts[3];
	int np = 0;
	for (const char *c = v->like; *c && np < 3;) {
		size_t n = strcspn(c, ",;");
		char *t = xstrndup(c, n);
		char *a = t;
		while (*a == ' ')
			a++;
		size_t l = strlen(a);
		while (l && a[l - 1] == ' ')
			a[--l] = 0;
		if (*a)
			parts[np++] = xstrdup(a);
		free(t);
		c += n;
		if (*c)
			c++;
	}
	char *ids[VIBE_EXT];
	int got = 0;
	bool failed = false;
	for (int i = 0; i < np; i++) {
		int want = (VIBE_EXT - got) / (np - i);
		if (want < 1)
			want = 1;
		char *args = mcp_extrefs_args(parts[i], want), *out = NULL;
		st = mcp_tool(p, "SearchExternalReferences", args, &out, &err, "the sounds-like search");
		free(args);
		free(err);
		err = NULL;
		if (st == 200)
			got += mcp_parse_extrefs(out, ids + got, want > VIBE_EXT - got ? VIBE_EXT - got : want);
		else
			failed = true;
		free(out);
	}
	for (int i = 0; i < np; i++)
		free(parts[i]);
	if (failed && !got)
		return; /* try again next time */
	for (int i = 0; i < v->next; i++)
		free(v->ext[i]);
	v->next = 0;
	for (int i = 0; i < got; i++)
		v->ext[v->next++] = ids[i];
	str_set(&v->ext_for, v->like);
}

/* Plays a vibe (saved id or "draft"). Its vocals choice becomes the instrumental setting. */
static void play_vibe(struct player *p, const char *id)
{
	plat_mutex_lock(&p->m);
	const struct vibe *cur = vibes_get(&p->vibes, id);
	if (!cur) {
		set_message(p, "That vibe doesn't exist any more.");
		plat_mutex_unlock(&p->m);
		return;
	}
	struct vibe v;
	vibe_copy(&v, cur);
	plat_mutex_unlock(&p->m);
	if (vibe_needs_match(&v)) {
		match_like(p, &v);
		plat_mutex_lock(&p->m);
		struct vibe *again = (struct vibe *)vibes_get(&p->vibes, id);
		if (again && str_eq(again->like, v.like) && v.next) { /* keep the match with the vibe */
			for (int i = 0; i < again->next; i++)
				free(again->ext[i]);
			again->next = 0;
			for (int i = 0; i < v.next; i++)
				again->ext[again->next++] = xstrdup(v.ext[i]);
			str_set(&again->ext_for, v.ext_for);
			save_vibes(p);
			p->vibe_seq++;
		} else if (again && str_eq(again->like, v.like)) {
			str_set(&again->ext_for, v.ext_for); /* matched nothing: don't ask again */
		}
		plat_mutex_unlock(&p->m);
	}
	plat_mutex_lock(&p->m);
	p->instrumental = !v.vocals;
	p->dirty = true;
	plat_mutex_unlock(&p->m);
	select_station(p, "vibe", id, NULL);
	vibe_free(&v);
}

static void vibe_command(struct player *p, const char *name, const char *arg)
{
	if (str_eq(name, "vibe") && arg) {
		play_vibe(p, arg);
	} else if (str_eq(name, "vibe_slot") && arg) {
		int n = atoi(arg);
		plat_mutex_lock(&p->m);
		char *id = n >= 1 && n <= VIBE_SLOTS && n <= p->vibes.n ? xstrdup(p->vibes.v[n - 1].id) : NULL;
		if (!id)
			set_message(p, "No vibe saved in that slot yet. Save one in the dock's Vibe tab.");
		plat_mutex_unlock(&p->m);
		if (id)
			play_vibe(p, id);
		free(id);
	} else if ((str_eq(name, "vibe_play") || str_eq(name, "vibe_save")) && arg) {
		struct vibe v;
		if (!vibe_parse(arg, &v)) {
			vibe_free(&v);
			return;
		}
		bool save = str_eq(name, "vibe_save");
		/* reuse a match already made for the same text */
		plat_mutex_lock(&p->m);
		const struct vibe *known = save && v.id ? vibes_get(&p->vibes, v.id) : NULL;
		if (!known || !str_eq(known->like, v.like))
			known = p->vibes.has_draft && str_eq(p->vibes.draft.like, v.like) ? &p->vibes.draft : NULL;
		if (known && v.like && str_eq(known->ext_for, v.like)) {
			for (int i = 0; i < v.next; i++)
				free(v.ext[i]);
			v.next = 0;
			for (int i = 0; i < known->next; i++)
				v.ext[v.next++] = xstrdup(known->ext[i]);
			str_set(&v.ext_for, known->ext_for);
		}
		plat_mutex_unlock(&p->m);
		if (!v.like) {
			for (int i = 0; i < v.next; i++)
				free(v.ext[i]);
			v.next = 0;
			str_set(&v.ext_for, NULL);
		}
		match_like(p, &v);
		plat_mutex_lock(&p->m);
		char *play_id = NULL;
		bool restart = true;
		if (save) {
			if (str_eq(v.id, "draft"))
				str_set(&v.id, NULL);
			int at = vibes_put(&p->vibes, &v);
			if (at < 0) {
				set_message(p, "You can save up to 12 vibes. Delete one first.");
			} else {
				play_id = xstrdup(p->vibes.v[at].id);
				/* already hearing exactly this from the builder: keep the song going */
				restart = !(str_eq(p->station.kind, "vibe") &&
					    (str_eq(p->station.key, "draft") || str_eq(p->station.key, play_id)));
				if (!restart) {
					apply_station(p, "vibe", play_id, NULL);
					p->instrumental = !v.vocals;
				}
			}
		} else {
			str_set(&v.id, "draft");
			vibe_free(&p->vibes.draft);
			vibe_copy(&p->vibes.draft, &v);
			p->vibes.has_draft = true;
			play_id = xstrdup("draft");
		}
		save_vibes(p);
		p->vibe_seq++;
		plat_mutex_unlock(&p->m);
		if (play_id && restart)
			play_vibe(p, play_id);
		free(play_id);
		vibe_free(&v);
	} else if (str_eq(name, "vibe_delete") && arg) {
		plat_mutex_lock(&p->m);
		if (vibes_remove(&p->vibes, arg)) {
			save_vibes(p);
			p->vibe_seq++;
		}
		plat_mutex_unlock(&p->m);
	}
}

static void do_login(struct player *p)
{
	char redirect[96], *err = NULL;
	snprintf(redirect, sizeof redirect, "http://127.0.0.1:%d/callback", p->cfg.port);
	char *url = auth_begin(&p->auth, redirect, &err);
	plat_mutex_lock(&p->m);
	if (url) {
		p->signing_in = true;
		set_message(p, "Finish signing in in your browser.");
	} else {
		set_message(p, err);
	}
	plat_mutex_unlock(&p->m);
	if (url && p->cfg.open_url)
		p->cfg.open_url(url);
	free(url);
	free(err);
}

static void handle(struct player *p, const char *name, const char *arg)
{
	if (str_eq(name, "toggle") || str_eq(name, "play") || str_eq(name, "pause")) {
		plat_mutex_lock(&p->m);
		bool idle = !p->has_current && !p->has_pending;
		bool pause = str_eq(name, "pause") || (str_eq(name, "toggle") && !idle && !p->paused && p->want_play);
		if (pause) {
			p->paused = true;
			if (p->has_current)
				p->status = ST_PAUSED;
		} else {
			p->paused = false;
			p->want_play = true;
			if (p->has_current)
				p->status = ST_PLAYING;
		}
		plat_mutex_unlock(&p->m);
		engine_set_paused(p->eng, pause);
	} else if (str_eq(name, "next")) {
		plat_mutex_lock(&p->m);
		p->want_play = true;
		p->paused = false;
		bool queued = p->has_pending && engine_has_queued(p->eng) && p->pending_hist != -2;
		plat_mutex_unlock(&p->m);
		engine_set_paused(p->eng, false);
		if (queued) { /* already downloaded: switch now */
			plat_mutex_lock(&p->m);
			struct es_track t = {0};
			es_track_copy(&t, &p->pending);
			int hist = p->pending_hist;
			plat_mutex_unlock(&p->m);
			char *err = NULL;
			int st;
			if (!load_track(p, &t, QUEUE_NOW, hist, &err, &st))
				note_failure(p, err, st);
			free(err);
			es_track_free(&t);
		} else {
			advance(p, QUEUE_NOW);
		}
	} else if (str_eq(name, "prev")) {
		plat_mutex_lock(&p->m);
		struct es_track t = {0};
		int hist = -2;
		bool have = false;
		if (p->has_current && (p->pos > 4.0 || p->hist_pos <= 0)) {
			es_track_copy(&t, &p->current); /* restart this song */
			have = true;
		} else if (p->hist_pos > 0 && p->hist_pos - 1 < (int)p->history.n) {
			es_track_copy(&t, &p->history.v[p->hist_pos - 1]);
			hist = p->hist_pos - 1;
			have = true;
		}
		p->paused = false;
		plat_mutex_unlock(&p->m);
		engine_set_paused(p->eng, false);
		if (have) {
			char *err = NULL;
			int st;
			if (!load_track(p, &t, QUEUE_NOW, hist, &err, &st))
				note_failure(p, err, st);
			free(err);
		}
		es_track_free(&t);
	} else if (str_eq(name, "random")) {
		random_genre(p);
	} else if (str_eq(name, "fav")) {
		toggle_fav(p, NULL);
	} else if (str_eq(name, "favtrack")) {
		toggle_fav(p, arg);
	} else if (str_eq(name, "shuffle") || str_eq(name, "instrumental") || str_eq(name, "overlay")) {
		plat_mutex_lock(&p->m);
		bool *flag = str_eq(name, "shuffle") ? &p->shuffle : str_eq(name, "instrumental") ? &p->instrumental : &p->overlay_on;
		*flag = arg && *arg ? str_eq(arg, "1") || str_eq(arg, "true") || str_eq(arg, "on") : !*flag;
		if (!str_eq(name, "overlay")) {
			reset_pool(p); /* upcoming songs follow the new setting */
			if (p->has_pending && p->pending_hist == -1) {
				engine_clear_queued(p->eng);
				p->has_pending = false;
			}
		}
		p->dirty = true;
		plat_mutex_unlock(&p->m);
	} else if (str_eq(name, "mini")) {
		if (p->cfg.host_cmd)
			p->cfg.host_cmd(p->cfg.host_ud, "mini");
	} else if (str_eq(name, "option") && arg) {
		const struct option_def *o = option_find(arg);
		if (o)
			select_station(p, o->kind == OPT_PRESET ? "preset" : "genre", arg, NULL);
	} else if (str_eq(name, "mood") && arg) {
		select_station(p, "mood", arg, NULL);
	} else if (str_eq(name, "search") && arg && *arg) {
		select_station(p, "search", arg, NULL);
	} else if (str_eq(name, "favorites")) {
		select_station(p, "favorites", "favorites", NULL);
	} else if (str_eq(name, "similar")) {
		plat_mutex_lock(&p->m);
		char *id = p->has_current ? xstrdup(p->current.id) : NULL;
		struct sbuf l = {0};
		if (id)
			sb_printf(&l, "Like \"%s\"", p->current.title);
		plat_mutex_unlock(&p->m);
		if (id)
			select_station(p, "similar", id, l.s);
		free(id);
		sb_free(&l);
	} else if (str_eq(name, "find") && arg) {
		find_tracks(p, arg);
	} else if (str_eq(name, "track") && arg && *arg) {
		play_specific(p, arg);
	} else if (str_eq(name, "genre_next") || str_eq(name, "genre_prev")) {
		cycle_genre(p, str_eq(name, "genre_next") ? 1 : -1);
	} else if (str_eq(name, "vol") && arg) {
		int v = atoi(arg);
		v = v < 0 ? 0 : v > 100 ? 100 : v;
		plat_mutex_lock(&p->m);
		p->volume = v;
		p->dirty = true;
		plat_mutex_unlock(&p->m);
		engine_set_volume(p->eng, (float)v / 100.f);
	} else if (!strncmp(name, "vibe", 4)) {
		vibe_command(p, name, arg);
	} else if (str_eq(name, "login")) {
		do_login(p);
	} else if (str_eq(name, "logout")) {
		auth_sign_out(&p->auth);
		engine_stop(p->eng);
		plat_mutex_lock(&p->m);
		p->has_current = p->has_pending = false;
		p->want_play = false;
		p->status = ST_SIGNIN;
		set_message(p, NULL);
		plat_mutex_unlock(&p->m);
	} else if (str_eq(name, "code") && arg) {
		/* arg = "<code>\n<state>" */
		const char *nl = strchr(arg, '\n');
		char *code = nl ? xstrndup(arg, (size_t)(nl - arg)) : xstrdup(arg);
		char *err = NULL;
		bool ok = auth_finish(&p->auth, code, nl ? nl + 1 : "", &err);
		free(code);
		plat_mutex_lock(&p->m);
		p->signing_in = false;
		set_message(p, ok ? NULL : err);
		if (ok) {
			p->status = ST_IDLE;
			p->tax_retry_at = 0;
		}
		plat_mutex_unlock(&p->m);
		free(err);
	}
}

/* ------------------------------------------------------------------ worker */

static void tick(struct player *p)
{
	enum auth_mode mode = auth_mode(&p->auth);
	plat_mutex_lock(&p->m);
	if (mode == AUTH_NONE) {
		if (p->status != ST_SIGNIN && !p->has_current)
			p->status = ST_SIGNIN;
		plat_mutex_unlock(&p->m);
		return;
	}
	if (p->status == ST_SIGNIN)
		p->status = p->has_current ? (p->paused ? ST_PAUSED : ST_PLAYING) : ST_IDLE;
	int64_t now = unix_now();
	bool may_tax = now >= p->tax_retry_at;
	plat_mutex_unlock(&p->m);
	if (may_tax) {
		int be = BE_PARTNER;
		char *err = NULL;
		int st = detect_backend(p, &be, &err);
		free(err);
		plat_mutex_lock(&p->m);
		bool need_tax = st == 200 && (p->genres.n == 0 || now - p->tax_fetched > TAXONOMY_TTL ||
					      !str_eq(p->tax_source ? p->tax_source : "api", be == BE_MCP ? "mcp" : "api") ||
					      (be == BE_MCP && !p->verifying && p->tax_cv != CATALOG_CANDIDATES_VERSION));
		if (st != 200)
			p->tax_retry_at = now + 30; /* offline or refused: playback reports it; try again later */
		plat_mutex_unlock(&p->m);
		if (need_tax)
			load_taxonomy(p, be);
	}

	plat_mutex_lock(&p->m);
	now = unix_now();
	bool playing_wanted = p->want_play && !p->paused && now >= p->retry_at;
	bool has_pending = p->has_pending, has_current = p->has_current;
	double left = p->dur - p->pos;
	if (p->dirty)
		save_settings(p);
	if (p->links_dirty)
		save_links(p);
	plat_mutex_unlock(&p->m);
	if (playing_wanted) {
		bool idle = engine_is_idle(p->eng);
		if (idle && !has_pending) {
			plat_mutex_lock(&p->m);
			p->has_current = false;
			plat_mutex_unlock(&p->m);
			advance(p, QUEUE_NOW);
			return;
		}
		if (has_current && !has_pending && left > 0 && left < PREFETCH_SECONDS) {
			advance(p, QUEUE_AFTER);
			return;
		}
	}
	verify_step(p); /* background catalog check, only when there's nothing else to do */
}

static void *worker_main(void *arg)
{
	struct player *p = arg;
	plat_mutex_lock(&p->m);
	while (!p->quit) {
		if (p->qh == p->qt) /* the catalog check goes faster than the usual housekeeping pace */
			plat_cond_wait_ms(&p->cv, &p->m, p->verifying && p->be == BE_MCP ? 30 : 250);
		if (p->quit)
			break;
		if (p->qh != p->qt) {
			struct cmd c = p->q[p->qh];
			p->qh = (p->qh + 1) % QCAP;
			plat_mutex_unlock(&p->m);
			handle(p, c.name, c.arg);
			free(c.name);
			free(c.arg);
			plat_mutex_lock(&p->m);
			continue;
		}
		plat_mutex_unlock(&p->m);
		tick(p);
		plat_mutex_lock(&p->m);
	}
	if (p->dirty)
		save_settings(p);
	if (p->links_dirty)
		save_links(p);
	plat_mutex_unlock(&p->m);
	return NULL;
}

/* ------------------------------------------------------------------ public API */

struct player *player_create(const struct player_cfg *cfg)
{
	struct player *p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;
	p->cfg = *cfg;
	p->dir = xstrdup(cfg->config_dir);
	p->cfg.config_dir = p->dir;
	plat_mutex_init(&p->m);
	plat_cond_init(&p->cv);
	p->eng = engine_create();
	p->hist_pos = -1;
	char *secrets = path_in(p, "secrets.bin");
	auth_init(&p->auth, secrets, cfg->http, cfg->http_ud);
	free(secrets);
	mcp_init(&p->mcp, cfg->http, cfg->http_ud, ES_MCP_URL, cfg->log);
	auth_load(&p->auth);
	plat_mutex_lock(&p->m);
	load_state(p);
	p->status = auth_mode(&p->auth) == AUTH_NONE ? ST_SIGNIN : ST_IDLE;
	plat_mutex_unlock(&p->m);
	engine_set_volume(p->eng, (float)p->volume / 100.f);
	plat_thread_create(&p->audio, audio_main, p);
	plat_thread_create(&p->worker, worker_main, p);
	return p;
}

void player_destroy(struct player *p)
{
	if (!p)
		return;
	plat_mutex_lock(&p->m);
	p->quit = true;
	plat_cond_broadcast(&p->cv);
	plat_mutex_unlock(&p->m);
	plat_thread_join(p->worker);
	plat_thread_join(p->audio);
	while (p->qh != p->qt) {
		free(p->q[p->qh].name);
		free(p->q[p->qh].arg);
		p->qh = (p->qh + 1) % QCAP;
	}
	engine_destroy(p->eng);
	auth_free(&p->auth);
	mcp_free(&p->mcp);
	vibes_clear(&p->vibes);
	free(p->pool_cursor);
	free(p->tax_source);
	es_tags_clear(&p->vg);
	es_tags_clear(&p->vm);
	es_tags_clear(&p->okg);
	es_tags_clear(&p->okm);
	es_track_free(&p->current);
	es_track_free(&p->pending);
	es_tracks_clear(&p->history);
	es_tracks_clear(&p->pool);
	es_tracks_clear(&p->favorites);
	es_tracks_clear(&p->results);
	es_tags_clear(&p->genres);
	es_tags_clear(&p->moods);
	es_tags_clear(&p->featured_moods);
	station_free(&p->station);
	for (int i = 0; i < RECENT; i++)
		free(p->recent[i]);
	for (size_t i = 0; i < p->nlinks; i++) {
		free(p->links[i].id);
		free(p->links[i].url);
	}
	free(p->links);
	for (int i = 0; i < MP3_CACHE; i++) {
		free(p->mp3[i].id);
		free(p->mp3[i].data);
	}
	free(p->cover);
	free(p->pending_cover);
	free(p->message);
	free(p->results_query);
	free(p->results_error);
	free(p->dir);
	plat_cond_destroy(&p->cv);
	plat_mutex_destroy(&p->m);
	free(p);
}

void player_cmd(struct player *p, const char *name, const char *arg)
{
	if (!p || !name)
		return;
	plat_mutex_lock(&p->m);
	int next = (p->qt + 1) % QCAP;
	if (next != p->qh) {
		p->q[p->qt].name = xstrdup(name);
		p->q[p->qt].arg = xstrdup(arg);
		p->qt = next;
		plat_cond_broadcast(&p->cv);
	}
	plat_mutex_unlock(&p->m);
}

void player_set_client_id(struct player *p, const char *id)
{
	auth_set_client_id(&p->auth, id);
}

void player_set_api_key(struct player *p, const char *key)
{
	auth_set_api_key(&p->auth, key);
	mcp_reset(&p->mcp);
	plat_mutex_lock(&p->m);
	p->be = BE_UNKNOWN; /* find out again which service this key is for */
	p->be_gen++;
	p->verify_retry_at = 0;
	p->tax_retry_at = 0;
	p->retry_at = 0;
	set_message(p, NULL);
	if (p->status == ST_ERROR && !p->has_current)
		p->status = ST_IDLE;
	plat_cond_broadcast(&p->cv);
	plat_mutex_unlock(&p->m);
}

bool player_has_api_key(struct player *p)
{
	return auth_has_api_key(&p->auth);
}

void player_set_fades(struct player *p, uint32_t skip_ms, uint32_t end_ms)
{
	engine_set_fades(p->eng, skip_ms, end_ms);
}

void player_auth_callback(struct player *p, const char *code, const char *state, const char *error)
{
	if (error && *error) {
		plat_mutex_lock(&p->m);
		p->signing_in = false;
		set_message(p, "Sign-in was cancelled or refused.");
		plat_mutex_unlock(&p->m);
		return;
	}
	struct sbuf a = {0};
	sb_printf(&a, "%s\n%s", code ? code : "", state ? state : "");
	player_cmd(p, "code", a.s);
	sb_free(&a);
}

static void copy_str(char *dst, size_t n, const char *src)
{
	snprintf(dst, n, "%s", src ? src : "");
}

void player_view(struct player *p, struct player_view *v)
{
	memset(v, 0, sizeof(*v));
	plat_mutex_lock(&p->m);
	v->status = p->status;
	v->has_track = p->has_current;
	if (p->has_current) {
		copy_str(v->title, sizeof v->title, p->current.title);
		copy_str(v->artists, sizeof v->artists, p->current.artists);
		copy_str(v->genre, sizeof v->genre, p->current.genre);
		copy_str(v->mood, sizeof v->mood, p->current.mood);
		v->favorite = es_tracks_find(&p->favorites, p->current.id) >= 0;
	}
	copy_str(v->station, sizeof v->station, p->station.label);
	copy_str(v->message, sizeof v->message, p->message);
	v->position = p->pos;
	v->duration = p->dur;
	memcpy(v->levels, p->levels, sizeof v->levels);
	v->seq = p->seq;
	v->cover_seq = p->cover_seq;
	v->shuffle = p->shuffle;
	v->offline = p->offline;
	plat_mutex_unlock(&p->m);
}

bool player_cover(struct player *p, uint32_t *seq, unsigned char **data, size_t *len, char *ctype, size_t ctype_n)
{
	plat_mutex_lock(&p->m);
	bool ok = p->cover && p->cover_len;
	if (ok) {
		*data = malloc(p->cover_len);
		if (*data) {
			memcpy(*data, p->cover, p->cover_len);
			*len = p->cover_len;
		} else {
			ok = false;
		}
		if (ctype)
			snprintf(ctype, ctype_n, "%s", p->cover_type);
	}
	if (seq)
		*seq = p->cover_seq;
	plat_mutex_unlock(&p->m);
	return ok;
}

/* What a station asks Epidemic Sound for, including the tempo limit where the service applies one. lock held */
static void how_json(struct player *p, struct sbuf *b, const struct station *s)
{
	if ((s->bpm_min > 0 || s->bpm_max > 0) && p->be == BE_MCP && auth_mode(&p->auth) == AUTH_APIKEY) {
		struct sbuf h = {0};
		sb_puts(&h, s->how ? s->how : "");
		if (s->bpm_min > 0 && s->bpm_max > 0)
			sb_printf(&h, "; tempo %d-%d BPM", s->bpm_min, s->bpm_max);
		else if (s->bpm_max > 0)
			sb_printf(&h, "; tempo up to %d BPM", s->bpm_max);
		else
			sb_printf(&h, "; tempo from %d BPM", s->bpm_min);
		sb_json_str(b, h.s);
		sb_free(&h);
	} else {
		sb_json_str(b, s->how);
	}
}

static const char *status_name(enum player_status s)
{
	switch (s) {
	case ST_SIGNIN: return "signin";
	case ST_IDLE: return "idle";
	case ST_LOADING: return "loading";
	case ST_PLAYING: return "playing";
	case ST_PAUSED: return "paused";
	default: return "error";
	}
}

void player_state_json(struct player *p, struct sbuf *b)
{
	enum auth_mode mode = auth_mode(&p->auth);
	bool has_client = auth_has_client_id(&p->auth);
	plat_mutex_lock(&p->m);
	sb_printf(b, "{\"v\":1,\"seq\":%u,\"status\":\"%s\",\"message\":", p->seq, status_name(p->status));
	sb_json_str(b, p->message);
	sb_printf(b, ",\"offline\":%s,\"signingIn\":%s,\"account\":\"%s\",\"service\":\"%s\",\"clientId\":%s,\"track\":",
		  p->offline ? "true" : "false", p->signing_in ? "true" : "false",
		  mode == AUTH_CONNECT ? "connect" : mode == AUTH_APIKEY ? "apikey" : "none",
		  mode == AUTH_CONNECT ? "api" : mode == AUTH_NONE ? "" : p->be == BE_MCP ? "mcp" : p->be == BE_PARTNER ? "api" : "",
		  has_client ? "true" : "false");
	if (p->has_current) {
		es_track_json(b, &p->current);
		b->len--; /* reopen the object */
		sb_printf(b, ",\"favorite\":%s,\"cover\":", es_tracks_find(&p->favorites, p->current.id) >= 0 ? "true" : "false");
		if (p->cover_len) {
			char c[48];
			snprintf(c, sizeof c, "/cover?s=%u", p->cover_seq);
			sb_json_str(b, c);
		} else {
			sb_json_str(b, "");
		}
		sb_putn(b, "}", 1);
	} else {
		sb_puts(b, "null");
	}
	sb_printf(b, ",\"loadingNext\":%s,\"position\":%.2f,\"duration\":%.2f,\"levels\":[",
		  p->has_pending ? "true" : "false", p->pos, p->dur);
	for (int i = 0; i < ENGINE_BANDS; i++)
		sb_printf(b, "%s%.3f", i ? "," : "", p->levels[i]);
	sb_puts(b, "],\"station\":{\"kind\":");
	sb_json_str(b, p->station.kind);
	sb_puts(b, ",\"key\":");
	sb_json_str(b, p->station.key);
	sb_puts(b, ",\"label\":");
	sb_json_str(b, p->station.label);
	sb_puts(b, ",\"how\":");
	how_json(p, b, &p->station);
	sb_printf(b,
		  "},\"shuffle\":%s,\"instrumental\":%s,\"volume\":%d,\"overlay\":%s,\"mini\":%s,\"resultsSeq\":%u,"
		  "\"favSeq\":%u,\"taxSeq\":%u,\"vibeSeq\":%u,\"histLen\":%u}",
		  p->shuffle ? "true" : "false", p->instrumental ? "true" : "false", p->volume, p->overlay_on ? "true" : "false",
		  p->mini_on ? "true" : "false", p->results_seq, p->fav_seq, p->tax_seq, p->vibe_seq, (unsigned)p->history.n);
	plat_mutex_unlock(&p->m);
}

void player_catalog_json(struct player *p, struct sbuf *b)
{
	plat_mutex_lock(&p->m);
	sb_puts(b, "{\"options\":[");
	for (size_t i = 0; i < sonora_option_count; i++) {
		const struct option_def *o = &sonora_options[i];
		struct station s;
		station_for_option(&s, o->id, &p->genres, &p->moods);
		sb_puts(b, i ? ",{\"id\":" : "{\"id\":");
		sb_json_str(b, o->id);
		sb_puts(b, ",\"label\":");
		sb_json_str(b, o->label);
		sb_printf(b, ",\"kind\":\"%s\",\"blurb\":", o->kind == OPT_PRESET ? "preset" : "genre");
		sb_json_str(b, o->blurb);
		sb_puts(b, ",\"how\":");
		how_json(p, b, &s);
		sb_putn(b, "}", 1);
		station_free(&s);
	}
	sb_puts(b, "],\"moods\":[");
	for (size_t i = 0; i < p->moods.n; i++) {
		bool featured = false;
		for (size_t k = 0; k < p->featured_moods.n; k++)
			if (str_eq(p->featured_moods.v[k].id, p->moods.v[i].id))
				featured = true;
		sb_puts(b, i ? ",{\"id\":" : "{\"id\":");
		sb_json_str(b, p->moods.v[i].id);
		sb_puts(b, ",\"name\":");
		sb_json_str(b, p->moods.v[i].name);
		sb_printf(b, ",\"featured\":%s}", featured ? "true" : "false");
	}
	sb_puts(b, "],\"styles\":[");
	bool first_style = true;
	for (size_t i = 0; i < vibe_style_count; i++) {
		const struct es_tag *t = es_tags_find(&p->genres, vibe_styles[i].slug);
		if (!t)
			continue; /* Epidemic Sound doesn't have it: don't offer it */
		sb_puts(b, first_style ? "{\"id\":" : ",{\"id\":");
		first_style = false;
		sb_json_str(b, t->id);
		sb_puts(b, ",\"name\":");
		sb_json_str(b, vibe_styles[i].name);
		sb_puts(b, ",\"group\":");
		sb_json_str(b, vibe_styles[i].group);
		sb_putn(b, "}", 1);
	}
	sb_printf(b, "],\"taxonomyLoaded\":%s,\"checking\":%s,\"service\":\"%s\"}", p->genres.n ? "true" : "false",
		  p->verifying ? "true" : "false", p->be == BE_MCP ? "mcp" : "api");
	plat_mutex_unlock(&p->m);
}

void player_vibes_json(struct player *p, struct sbuf *b)
{
	plat_mutex_lock(&p->m);
	vibes_json(b, &p->vibes);
	plat_mutex_unlock(&p->m);
}

void player_favorites_json(struct player *p, struct sbuf *b)
{
	plat_mutex_lock(&p->m);
	es_tracks_json(b, &p->favorites);
	plat_mutex_unlock(&p->m);
}

void player_results_json(struct player *p, struct sbuf *b)
{
	plat_mutex_lock(&p->m);
	sb_puts(b, "{\"query\":");
	sb_json_str(b, p->results_query);
	sb_printf(b, ",\"loading\":%s,\"error\":", p->results_loading ? "true" : "false");
	sb_json_str(b, p->results_error);
	sb_puts(b, ",\"tracks\":");
	es_tracks_json(b, &p->results);
	sb_putn(b, "}", 1);
	plat_mutex_unlock(&p->m);
}

void player_history_json(struct player *p, struct sbuf *b)
{
	plat_mutex_lock(&p->m);
	sb_putn(b, "[", 1);
	int first = 1;
	for (int i = (int)p->history.n - 1; i >= 0 && i >= (int)p->history.n - 30; i--) {
		if (!first)
			sb_putn(b, ",", 1);
		first = 0;
		es_track_json(b, &p->history.v[i]);
	}
	sb_putn(b, "]", 1);
	plat_mutex_unlock(&p->m);
}

bool player_overlay_enabled(struct player *p)
{
	plat_mutex_lock(&p->m);
	bool r = p->overlay_on;
	plat_mutex_unlock(&p->m);
	return r;
}

void player_set_mini_visible(struct player *p, bool on)
{
	plat_mutex_lock(&p->m);
	p->mini_on = on;
	plat_mutex_unlock(&p->m);
}
