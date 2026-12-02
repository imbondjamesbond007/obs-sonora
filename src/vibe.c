/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "vibe.h"
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const struct style_def vibe_styles[] = {
	/* calm, to talk over */
	{"lo-fi-hip-hop", "Lo-fi Hip Hop", "Calm"},
	{"chillhop", "Chillhop", "Calm"},
	{"ambient", "Ambient", "Calm"},
	{"downtempo", "Downtempo", "Calm"},
	{"jazz", "Jazz", "Calm"},
	{"smooth-jazz", "Smooth Jazz", "Calm"},
	{"trip-hop", "Trip Hop", "Calm"},
	{"acoustic", "Acoustic", "Calm"},
	{"classical", "Classical", "Calm"},
	{"meditation", "Meditation", "Calm"},
	/* soft, with or without singing */
	{"bedroom-pop", "Bedroom Pop", "Indie"},
	{"indie-pop", "Indie Pop", "Indie"},
	{"indie-folk", "Indie Folk", "Indie"},
	{"folk-pop", "Folk Pop", "Indie"},
	{"contemporary-folk", "Contemporary Folk", "Indie"},
	{"dream-pop", "Dream Pop", "Indie"},
	{"singer-songwriter", "Singer-Songwriter", "Indie"},
	{"neo-soul", "Neo Soul", "Indie"},
	{"indie-rock", "Indie Rock", "Indie"},
	/* energy, for gaming */
	{"edm", "EDM", "Energy"},
	{"electronic", "Electronic", "Energy"},
	{"drum-and-bass", "Drum and Bass", "Energy"},
	{"dubstep", "Dubstep", "Energy"},
	{"trap", "Trap", "Energy"},
	{"synthwave", "Synthwave", "Energy"},
	{"breakbeat", "Breakbeat", "Energy"},
	{"house", "House", "Energy"},
	{"techno", "Techno", "Energy"},
	{"hip-hop", "Hip Hop", "Energy"},
	{"boom-bap", "Boom Bap", "Energy"},
	{"rock", "Rock", "Energy"},
	{"funk", "Funk", "Energy"},
	{"pop", "Pop", "Energy"},
	/* big moments */
	{"cinematic", "Cinematic", "Cinematic"},
	{"orchestral", "Orchestral", "Cinematic"},
	{"orchestral-hybrid", "Orchestral Hybrid", "Cinematic"},
};
const size_t vibe_style_count = sizeof(vibe_styles) / sizeof(vibe_styles[0]);

void vibe_free(struct vibe *v)
{
	free(v->id);
	free(v->name);
	free(v->like);
	free(v->ext_for);
	for (int i = 0; i < v->nstyles; i++)
		free(v->styles[i]);
	for (int i = 0; i < v->nmoods; i++)
		free(v->moods[i]);
	for (int i = 0; i < v->next; i++)
		free(v->ext[i]);
	memset(v, 0, sizeof(*v));
}

void vibe_copy(struct vibe *d, const struct vibe *s)
{
	memset(d, 0, sizeof(*d));
	d->id = xstrdup(s->id);
	d->name = xstrdup(s->name);
	d->like = xstrdup(s->like);
	d->ext_for = xstrdup(s->ext_for);
	d->tempo = s->tempo;
	d->vocals = s->vocals;
	for (int i = 0; i < s->nstyles; i++)
		d->styles[d->nstyles++] = xstrdup(s->styles[i]);
	for (int i = 0; i < s->nmoods; i++)
		d->moods[d->nmoods++] = xstrdup(s->moods[i]);
	for (int i = 0; i < s->next; i++)
		d->ext[d->next++] = xstrdup(s->ext[i]);
}

static bool is_slug(const char *s)
{
	if (!s || !*s || strlen(s) > 48)
		return false;
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '-'))
			return false;
	return true;
}

static bool is_ext_id(const char *s) /* Spotify ids: base62 */
{
	if (!s || !*s || strlen(s) > 40)
		return false;
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9')))
			return false;
	return true;
}

static char *clean_text(const char *s, size_t max) /* trimmed, no control characters, capped */
{
	if (!s)
		return NULL;
	while (*s == ' ' || *s == '\t')
		s++;
	struct sbuf b = {0};
	for (; *s && b.len < max; s++)
		if ((unsigned char)*s >= 0x20)
			sb_putn(&b, s, 1);
	while (b.len && b.s[b.len - 1] == ' ')
		b.s[--b.len] = 0;
	if (!b.len) {
		sb_free(&b);
		return NULL;
	}
	return sb_take(&b);
}

static void add_slug(char **arr, int *n, const char *s)
{
	if (*n >= VIBE_PICKS || !is_slug(s))
		return;
	for (int i = 0; i < *n; i++)
		if (str_eq(arr[i], s))
			return;
	arr[(*n)++] = xstrdup(s);
}

static int tempo_of(const char *s)
{
	if (str_eq(s, "slow"))
		return TEMPO_SLOW;
	if (str_eq(s, "medium"))
		return TEMPO_MEDIUM;
	if (str_eq(s, "fast"))
		return TEMPO_FAST;
	return TEMPO_ANY;
}

const char *vibe_tempo_name(int t)
{
	return t == TEMPO_SLOW ? "slow" : t == TEMPO_MEDIUM ? "medium" : t == TEMPO_FAST ? "fast" : "any";
}

void vibe_bpm(int tempo, int *bpm_min, int *bpm_max)
{
	*bpm_min = *bpm_max = 0;
	if (tempo == TEMPO_SLOW)
		*bpm_max = 100;
	else if (tempo == TEMPO_MEDIUM)
		*bpm_min = 90, *bpm_max = 125;
	else if (tempo == TEMPO_FAST)
		*bpm_min = 120;
}

bool vibe_needs_match(const struct vibe *v)
{
	return v->like && *v->like && !str_eq(v->like, v->ext_for);
}

bool vibe_from_json(const cJSON *j, struct vibe *v)
{
	memset(v, 0, sizeof(*v));
	if (!cJSON_IsObject(j))
		return false;
	const cJSON *x;
	if ((x = cJSON_GetObjectItemCaseSensitive(j, "id")) && cJSON_IsString(x) && (is_slug(x->valuestring)))
		v->id = xstrdup(x->valuestring);
	if ((x = cJSON_GetObjectItemCaseSensitive(j, "name")) && cJSON_IsString(x))
		v->name = clean_text(x->valuestring, 40);
	if (!v->name)
		v->name = xstrdup("My vibe");
	if ((x = cJSON_GetObjectItemCaseSensitive(j, "like")) && cJSON_IsString(x))
		v->like = clean_text(x->valuestring, 120);
	const cJSON *it;
	cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(j, "styles"))
	if (cJSON_IsString(it))
		add_slug(v->styles, &v->nstyles, it->valuestring);
	cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(j, "moods"))
	if (cJSON_IsString(it))
		add_slug(v->moods, &v->nmoods, it->valuestring);
	x = cJSON_GetObjectItemCaseSensitive(j, "tempo");
	v->tempo = cJSON_IsString(x) ? tempo_of(x->valuestring) : TEMPO_ANY;
	v->vocals = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "vocals"));
	cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(j, "ext"))
	if (cJSON_IsString(it) && v->next < VIBE_EXT && is_ext_id(it->valuestring))
		v->ext[v->next++] = xstrdup(it->valuestring);
	if ((x = cJSON_GetObjectItemCaseSensitive(j, "extFor")) && cJSON_IsString(x))
		v->ext_for = xstrdup(x->valuestring);
	return true;
}

bool vibe_parse(const char *json, struct vibe *v)
{
	cJSON *j = cJSON_Parse(json ? json : "");
	bool ok = vibe_from_json(j, v);
	cJSON_Delete(j);
	return ok;
}

void vibe_json(struct sbuf *b, const struct vibe *v)
{
	sb_puts(b, "{\"id\":");
	sb_json_str(b, v->id);
	sb_puts(b, ",\"name\":");
	sb_json_str(b, v->name);
	sb_puts(b, ",\"like\":");
	sb_json_str(b, v->like);
	sb_puts(b, ",\"styles\":[");
	for (int i = 0; i < v->nstyles; i++) {
		if (i)
			sb_putn(b, ",", 1);
		sb_json_str(b, v->styles[i]);
	}
	sb_puts(b, "],\"moods\":[");
	for (int i = 0; i < v->nmoods; i++) {
		if (i)
			sb_putn(b, ",", 1);
		sb_json_str(b, v->moods[i]);
	}
	sb_printf(b, "],\"tempo\":\"%s\",\"vocals\":%s,\"ext\":[", vibe_tempo_name(v->tempo), v->vocals ? "true" : "false");
	for (int i = 0; i < v->next; i++) {
		if (i)
			sb_putn(b, ",", 1);
		sb_json_str(b, v->ext[i]);
	}
	sb_puts(b, "],\"extFor\":");
	sb_json_str(b, v->ext_for);
	sb_putn(b, "}", 1);
}

void vibes_clear(struct vibes *l)
{
	for (int i = 0; i < l->n; i++)
		vibe_free(&l->v[i]);
	vibe_free(&l->draft);
	memset(l, 0, sizeof(*l));
}

static void seed(struct vibes *l, const char *json)
{
	struct vibe v;
	if (vibe_parse(json, &v) && l->n < VIBE_MAX)
		l->v[l->n++] = v;
	else
		vibe_free(&v);
}

void vibes_seed(struct vibes *l)
{
	/* slow and cozy, nothing sung, so it never fights your voice */
	seed(l, "{\"id\":\"chatting\",\"name\":\"Just Chatting\",\"styles\":[\"lo-fi-hip-hop\",\"chillhop\",\"ambient\","
		"\"jazz\",\"smooth-jazz\",\"acoustic\",\"downtempo\"],\"moods\":[\"relaxing\",\"dreamy\",\"peaceful\","
		"\"laid-back\"],\"tempo\":\"slow\",\"vocals\":false}");
	/* soft bedroom pop and indie folk, with singing */
	seed(l, "{\"id\":\"cozy-indie\",\"name\":\"Cozy indie\",\"styles\":[\"bedroom-pop\",\"indie-folk\",\"indie-pop\",\"folk-pop\",\"contemporary-folk\",\"dream-pop\"],"
		"\"moods\":[\"dreamy\",\"laid-back\",\"peaceful\",\"romantic\",\"hopeful\"],\"tempo\":\"slow\",\"vocals\":true}");
	/* fast beats for playing */
	seed(l, "{\"id\":\"gaming\",\"name\":\"Gaming\",\"styles\":[\"edm\",\"drum-and-bass\",\"dubstep\",\"trap\","
		"\"synthwave\",\"breakbeat\",\"electronic\"],\"moods\":[\"energetic\",\"epic\",\"restless\"],"
		"\"tempo\":\"fast\",\"vocals\":false}");
}

bool vibes_load(struct vibes *l, const char *json)
{
	cJSON *j = cJSON_Parse(json ? json : "");
	const cJSON *arr = cJSON_GetObjectItemCaseSensitive(j, "vibes");
	if (!cJSON_IsArray(arr)) {
		cJSON_Delete(j);
		return false;
	}
	const cJSON *it;
	cJSON_ArrayForEach(it, arr)
	{
		struct vibe v;
		if (l->n < VIBE_MAX && vibe_from_json(it, &v) && v.id && vibes_find(l, v.id) < 0 && !str_eq(v.id, "draft"))
			l->v[l->n++] = v;
		else
			vibe_free(&v);
	}
	const cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "draft");
	if (cJSON_IsObject(d) && vibe_from_json(d, &l->draft)) {
		str_set(&l->draft.id, "draft");
		l->has_draft = true;
	}
	cJSON_Delete(j);
	return true;
}

void vibes_json(struct sbuf *b, const struct vibes *l)
{
	sb_puts(b, "{\"vibes\":[");
	for (int i = 0; i < l->n; i++) {
		if (i)
			sb_putn(b, ",", 1);
		vibe_json(b, &l->v[i]);
	}
	sb_puts(b, "],\"draft\":");
	if (l->has_draft)
		vibe_json(b, &l->draft);
	else
		sb_puts(b, "null");
	sb_printf(b, ",\"slots\":%d,\"max\":%d}", VIBE_SLOTS, VIBE_MAX);
}

int vibes_find(const struct vibes *l, const char *id)
{
	for (int i = 0; i < l->n; i++)
		if (str_eq(l->v[i].id, id))
			return i;
	return -1;
}

const struct vibe *vibes_get(const struct vibes *l, const char *id)
{
	if (str_eq(id, "draft"))
		return l->has_draft ? &l->draft : NULL;
	int i = vibes_find(l, id);
	return i >= 0 ? &l->v[i] : NULL;
}

int vibes_put(struct vibes *l, const struct vibe *v)
{
	int at = v->id && !str_eq(v->id, "draft") ? vibes_find(l, v->id) : -1;
	if (at < 0 && l->n >= VIBE_MAX)
		return -1;
	struct vibe c;
	vibe_copy(&c, v);
	if (at < 0) {
		if (!c.id || str_eq(c.id, "draft") || vibes_find(l, c.id) >= 0) {
			uint8_t r[4];
			plat_random(r, sizeof r);
			char id[16];
			snprintf(id, sizeof id, "v%02x%02x%02x%02x", r[0], r[1], r[2], r[3]);
			str_set(&c.id, id);
		}
		at = l->n++;
	} else {
		vibe_free(&l->v[at]);
	}
	l->v[at] = c;
	return at;
}

bool vibes_remove(struct vibes *l, const char *id)
{
	int i = vibes_find(l, id);
	if (i < 0)
		return false;
	vibe_free(&l->v[i]);
	memmove(&l->v[i], &l->v[i + 1], (size_t)(l->n - i - 1) * sizeof(l->v[0]));
	l->n--;
	memset(&l->v[l->n], 0, sizeof(l->v[0]));
	return true;
}
