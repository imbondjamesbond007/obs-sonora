/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "api.h"
#include "cJSON.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

void es_track_free(struct es_track *t)
{
	free(t->id);
	free(t->title);
	free(t->artists);
	free(t->genre);
	free(t->mood);
	free(t->cover);
	memset(t, 0, sizeof(*t));
}

void es_track_copy(struct es_track *d, const struct es_track *s)
{
	d->id = xstrdup(s->id);
	d->title = xstrdup(s->title);
	d->artists = xstrdup(s->artists);
	d->genre = xstrdup(s->genre);
	d->mood = xstrdup(s->mood);
	d->cover = xstrdup(s->cover);
	d->bpm = s->bpm;
	d->vocals = s->vocals;
}

void es_tracks_push(struct es_tracks *l, const struct es_track *t)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 16;
		l->v = realloc(l->v, l->cap * sizeof(*l->v));
		if (!l->v)
			abort();
	}
	memset(&l->v[l->n], 0, sizeof(l->v[0]));
	es_track_copy(&l->v[l->n++], t);
}

void es_tracks_remove(struct es_tracks *l, size_t i)
{
	if (i >= l->n)
		return;
	es_track_free(&l->v[i]);
	memmove(&l->v[i], &l->v[i + 1], (l->n - i - 1) * sizeof(l->v[0]));
	l->n--;
}

void es_tracks_clear(struct es_tracks *l)
{
	for (size_t i = 0; i < l->n; i++)
		es_track_free(&l->v[i]);
	free(l->v);
	memset(l, 0, sizeof(*l));
}

ptrdiff_t es_tracks_find(const struct es_tracks *l, const char *id)
{
	for (size_t i = 0; i < l->n; i++)
		if (str_eq(l->v[i].id, id))
			return (ptrdiff_t)i;
	return -1;
}

void es_tags_push(struct es_tags *l, const char *id, const char *name)
{
	for (size_t i = 0; i < l->n; i++)
		if (str_eq(l->v[i].id, id))
			return;
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 32;
		l->v = realloc(l->v, l->cap * sizeof(*l->v));
		if (!l->v)
			abort();
	}
	l->v[l->n].id = xstrdup(id);
	l->v[l->n].name = xstrdup(name ? name : id);
	l->n++;
}

void es_tags_clear(struct es_tags *l)
{
	for (size_t i = 0; i < l->n; i++) {
		free(l->v[i].id);
		free(l->v[i].name);
	}
	free(l->v);
	memset(l, 0, sizeof(*l));
}

char *slugify(const char *name)
{
	struct sbuf b = {0};
	bool dash = false;
	for (const unsigned char *p = (const unsigned char *)(name ? name : ""); *p; p++) {
		if (isalnum(*p)) {
			if (dash && b.len)
				sb_putn(&b, "-", 1);
			dash = false;
			char c = (char)tolower(*p);
			sb_putn(&b, &c, 1);
		} else if (*p == '-' || *p == ' ' || *p == '_' || *p == '/' || *p == '&') {
			dash = true;
		}
	}
	return sb_take(&b);
}

const struct es_tag *es_tags_find(const struct es_tags *l, const char *key)
{
	for (size_t i = 0; i < l->n; i++)
		if (str_eq(l->v[i].id, key))
			return &l->v[i];
	for (size_t i = 0; i < l->n; i++) {
		char *s = slugify(l->v[i].name);
		bool m = str_eq(s, key);
		free(s);
		if (m)
			return &l->v[i];
	}
	return NULL;
}

static const char *jstr(const cJSON *o, const char *k)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

/* "name" of an object, or the string itself */
static const char *jname(const cJSON *v)
{
	if (cJSON_IsString(v))
		return v->valuestring;
	if (cJSON_IsObject(v)) {
		const char *n = jstr(v, "name");
		return n ? n : jstr(v, "displayName");
	}
	return NULL;
}

static char *join_names(const cJSON *arr, size_t max)
{
	struct sbuf b = {0};
	size_t n = 0;
	const cJSON *it;
	cJSON_ArrayForEach(it, arr)
	{
		const char *s = jname(it);
		if (!s || !*s)
			continue;
		if (n++)
			sb_puts(&b, ", ");
		sb_puts(&b, s);
		if (n >= max)
			break;
	}
	return b.len ? sb_take(&b) : (sb_free(&b), NULL);
}

static bool parse_track(const cJSON *o, struct es_track *t)
{
	memset(t, 0, sizeof(*t));
	/* some responses wrap the track: {"track": {...}} */
	const cJSON *inner = cJSON_GetObjectItemCaseSensitive(o, "track");
	if (cJSON_IsObject(inner))
		o = inner;
	const char *id = jstr(o, "id");
	if (!id)
		return false;
	t->id = xstrdup(id);
	t->title = xstrdup(jstr(o, "title") ? jstr(o, "title") : "Untitled");
	t->artists = join_names(cJSON_GetObjectItemCaseSensitive(o, "mainArtists"), 3);
	if (!t->artists)
		t->artists = join_names(cJSON_GetObjectItemCaseSensitive(o, "artists"), 3);
	if (!t->artists && jstr(o, "artists")) /* SONORA's own saved format */
		t->artists = xstrdup(jstr(o, "artists"));
	if (!t->artists)
		t->artists = xstrdup("Epidemic Sound");
	const cJSON *g = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(o, "genres"), 0);
	if (jname(g))
		t->genre = xstrdup(jname(g));
	else if (jstr(o, "genre") && *jstr(o, "genre"))
		t->genre = xstrdup(jstr(o, "genre"));
	const cJSON *m = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(o, "moods"), 0);
	if (jname(m))
		t->mood = xstrdup(jname(m));
	else if (jstr(o, "mood") && *jstr(o, "mood"))
		t->mood = xstrdup(jstr(o, "mood"));
	if (jstr(o, "cover") && *jstr(o, "cover"))
		t->cover = xstrdup(jstr(o, "cover"));
	const cJSON *img = cJSON_GetObjectItemCaseSensitive(o, "images");
	static const char *sizes[] = {"M", "L", "default", "S", "XS"};
	for (size_t i = 0; cJSON_IsObject(img) && i < 5 && !t->cover; i++)
		if (jstr(img, sizes[i]))
			t->cover = xstrdup(jstr(img, sizes[i]));
	if (!t->cover && jstr(o, "coverArtUrl"))
		t->cover = xstrdup(jstr(o, "coverArtUrl"));
	const cJSON *bpm = cJSON_GetObjectItemCaseSensitive(o, "bpm");
	t->bpm = cJSON_IsNumber(bpm) ? bpm->valueint : 0;
	t->vocals = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "hasVocals"));
	return true;
}

bool es_parse_tracks(const char *json, struct es_tracks *out)
{
	cJSON *root = cJSON_Parse(json ? json : "");
	if (!root)
		return false;
	const cJSON *arr = root;
	if (!cJSON_IsArray(arr)) {
		static const char *keys[] = {"tracks", "data", "items", "results"};
		arr = NULL;
		for (size_t i = 0; i < 4 && !arr; i++) {
			const cJSON *a = cJSON_GetObjectItemCaseSensitive(root, keys[i]);
			if (cJSON_IsArray(a))
				arr = a;
		}
	}
	if (!arr) {
		cJSON_Delete(root);
		return false;
	}
	const cJSON *it;
	cJSON_ArrayForEach(it, arr)
	{
		struct es_track t;
		if (parse_track(it, &t)) {
			if (es_tracks_find(out, t.id) < 0)
				es_tracks_push(out, &t);
			es_track_free(&t);
		}
	}
	cJSON_Delete(root);
	return true;
}

static void collect_tags(const cJSON *arr, struct es_tags *dst)
{
	const cJSON *it;
	cJSON_ArrayForEach(it, arr)
	{
		const char *id = jstr(it, "id");
		if (!id)
			id = jstr(it, "slug");
		if (id)
			es_tags_push(dst, id, jname(it));
	}
}

bool es_parse_taxonomy(const char *json, struct es_tags *genres, struct es_tags *moods, int *next_offset)
{
	cJSON *root = cJSON_Parse(json ? json : "");
	if (!root)
		return false;
	bool any = false;
	const cJSON *g = cJSON_GetObjectItemCaseSensitive(root, "genres");
	const cJSON *m = cJSON_GetObjectItemCaseSensitive(root, "moods");
	if (cJSON_IsArray(g) && genres) {
		collect_tags(g, genres);
		any = true;
	}
	if (cJSON_IsArray(m) && moods) {
		collect_tags(m, moods);
		any = true;
	}
	if (next_offset) {
		*next_offset = -1;
		const cJSON *links = cJSON_GetObjectItemCaseSensitive(root, "links");
		const char *next = jstr(links, "next");
		const cJSON *pg = cJSON_GetObjectItemCaseSensitive(root, "pagination");
		const cJSON *off = cJSON_GetObjectItemCaseSensitive(pg, "offset");
		const cJSON *lim = cJSON_GetObjectItemCaseSensitive(pg, "limit");
		if (next && *next && cJSON_IsNumber(off) && cJSON_IsNumber(lim))
			*next_offset = off->valueint + lim->valueint;
	}
	cJSON_Delete(root);
	return any;
}

bool es_parse_download(const char *json, char **url, int64_t *expires)
{
	cJSON *root = cJSON_Parse(json ? json : "");
	const char *u = root ? jstr(root, "url") : NULL;
	if (!u) {
		cJSON_Delete(root);
		return false;
	}
	*url = xstrdup(u);
	*expires = iso8601_to_unix(jstr(root, "expires"));
	if (*expires == 0)
		*expires = unix_now() + 3600;
	cJSON_Delete(root);
	return true;
}

bool es_parse_token(const char *json, char **access, char **refresh, int *expires_in, int *refresh_expires_in,
		    char **error)
{
	cJSON *root = cJSON_Parse(json ? json : "");
	if (!root) {
		*error = xstrdup("unreadable response from the sign-in server");
		return false;
	}
	const char *at = jstr(root, "access_token");
	if (!at) {
		const char *e = jstr(root, "error_description");
		if (!e)
			e = jstr(root, "error");
		*error = xstrdup(e ? e : "sign-in failed");
		cJSON_Delete(root);
		return false;
	}
	*access = xstrdup(at);
	*refresh = xstrdup(jstr(root, "refresh_token"));
	const cJSON *ei = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
	const cJSON *re = cJSON_GetObjectItemCaseSensitive(root, "refresh_expires_in");
	*expires_in = cJSON_IsNumber(ei) ? ei->valueint : 300;
	*refresh_expires_in = cJSON_IsNumber(re) ? re->valueint : 0; /* 0 = no expiry given (offline token) */
	cJSON_Delete(root);
	return true;
}

void es_track_json(struct sbuf *b, const struct es_track *t)
{
	sb_puts(b, "{\"id\":");
	sb_json_str(b, t->id);
	sb_puts(b, ",\"title\":");
	sb_json_str(b, t->title);
	sb_puts(b, ",\"artists\":");
	sb_json_str(b, t->artists);
	sb_puts(b, ",\"genre\":");
	sb_json_str(b, t->genre);
	sb_puts(b, ",\"mood\":");
	sb_json_str(b, t->mood);
	sb_puts(b, ",\"cover\":");
	sb_json_str(b, t->cover);
	sb_printf(b, ",\"bpm\":%d,\"hasVocals\":%s}", t->bpm, t->vocals ? "true" : "false");
}

void es_tracks_json(struct sbuf *b, const struct es_tracks *l)
{
	sb_putn(b, "[", 1);
	for (size_t i = 0; i < l->n; i++) {
		if (i)
			sb_putn(b, ",", 1);
		es_track_json(b, &l->v[i]);
	}
	sb_putn(b, "]", 1);
}
