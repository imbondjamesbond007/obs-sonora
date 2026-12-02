/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "catalog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Candidate slugs are tried against the live taxonomy; only the ones Epidemic Sound actually lists are used. */
const struct option_def sonora_options[] = {
	/* ---- modes ---- */
	{"mode-gaming", "Gaming mode", OPT_PRESET, false,
	 {"electronica", "edm", "dubstep", "drum-and-bass", "synthwave", "trailer", "cinematic", "action"},
	 {"energetic", "epic", "heavy-ponderous", "angry"}, "gaming", "Intense, energetic, cinematic action"},
	/* calm and aesthetic: lo-fi and ambient that is relaxing/dreamy/peaceful, slow, no vocals. ("beats" and
	   "chillout" were too broad: they let upbeat house in.) */
	{"mode-chill", "Chill mode", OPT_PRESET, false, {"ambient", "lo-fi-hip-hop", "chillhop", "downtempo", "lo-fi"},
	 {"relaxing", "laid-back", "dreamy", "peaceful", "floating"}, "lofi chill", "Calm, aesthetic lo-fi and ambient", 95},
	{"mode-horror", "Horror mode", OPT_PRESET, false,
	 {"horror", "dark-ambient", "drone"},
	 {"scary", "suspense", "mysterious", "dark", "creepy"}, "horror suspense", "Dark ambient, suspense, tension"},
	{"mode-cinematic", "Cinematic mode", OPT_PRESET, false,
	 {"orchestral", "cinematic", "film-score", "trailer", "epic-orchestral", "classical"},
	 {"epic", "sentimental", "dramatic", "hopeful", "emotional"}, "cinematic orchestral",
	 "Emotional, orchestral, dramatic"},
	{"mode-fun", "Fun mode", OPT_PRESET, false,
	 {"comedy", "funk", "pop"},
	 {"happy", "funny", "quirky", "playful", "eccentric"}, "fun upbeat", "Playful, upbeat, comedy"},

	/* ---- genre choices ---- */
	{"gaming", "Gaming", OPT_GENRE, true, {"electronica", "edm", "dubstep", "synthwave"},
	 {"energetic", "epic"}, "gaming", "Energetic electronic"},
	{"cinematic", "Cinematic", OPT_GENRE, false,
	 {"cinematic", "film-score", "orchestral", "trailer", "epic-orchestral", "orchestral-hybrid"}, {"epic"}, "cinematic",
	 ""},
	{"electronic", "Electronic", OPT_GENRE, false, {"electronica", "electronic", "edm", "house", "techno"}, {0},
	 "electronic", ""},
	{"ambient", "Ambient", OPT_GENRE, false, {"ambient"}, {"floating", "peaceful"}, "ambient", ""},
	{"chill", "Chill", OPT_GENRE, true, {"chillhop", "lo-fi-hip-hop", "downtempo", "ambient"},
	 {"laid-back", "relaxing", "peaceful", "dreamy"}, "chill", "", 100},
	{"lofi", "Lo-fi", OPT_GENRE, false, {"lo-fi-hip-hop", "lofi-hip-hop", "lo-fi", "chillhop"}, {"laid-back"}, "lofi",
	 "", 100},
	{"rock", "Rock", OPT_GENRE, false, {"rock"}, {0}, "rock", ""},
	{"hiphop", "Hip-hop", OPT_GENRE, false, {"hip-hop", "hiphop", "rap"}, {0}, "hip hop", ""},
	{"horror", "Horror", OPT_GENRE, false, {"horror", "dark-ambient"}, {"scary", "creepy", "dark"}, "horror", ""},
	{"suspense", "Suspense", OPT_GENRE, true, {"thriller"}, {"suspense", "mysterious", "dark"}, "suspense", ""},
	{"emotional", "Emotional", OPT_GENRE, true, {0}, {"sentimental", "sad", "emotional", "hopeful"}, "emotional", ""},
	{"adventure", "Adventure", OPT_GENRE, true, {"adventure"}, {"epic", "adventurous", "hopeful"}, "adventure", ""},
	{"action", "Action", OPT_GENRE, true, {"action", "trailer", "chase", "orchestral-hybrid"},
	 {"epic", "energetic", "heavy-ponderous", "angry"},
	 "action", ""},
	{"comedy", "Comedy", OPT_GENRE, true, {"comedy"}, {"funny", "quirky", "eccentric", "playful"}, "comedy", ""},
};
const size_t sonora_option_count = sizeof(sonora_options) / sizeof(sonora_options[0]);

const struct option_def *option_find(const char *id)
{
	for (size_t i = 0; i < sonora_option_count; i++)
		if (str_eq(sonora_options[i].id, id))
			return &sonora_options[i];
	return NULL;
}

void station_free(struct station *s)
{
	free(s->key);
	free(s->label);
	free(s->how);
	for (int i = 0; i < s->nvariants; i++)
		free(s->variants[i]);
	memset(s, 0, sizeof(*s));
}

void station_copy(struct station *d, const struct station *s)
{
	memset(d, 0, sizeof(*d));
	memcpy(d->kind, s->kind, sizeof(d->kind));
	d->key = xstrdup(s->key);
	d->label = xstrdup(s->label);
	d->how = xstrdup(s->how);
	d->nvariants = s->nvariants;
	d->bpm_min = s->bpm_min;
	d->bpm_max = s->bpm_max;
	for (int i = 0; i < s->nvariants; i++)
		d->variants[i] = xstrdup(s->variants[i]);
}

static void set_kind(struct station *s, const char *k)
{
	strncpy(s->kind, k, sizeof(s->kind) - 1);
}

static void add_variant(struct station *s, const char *q)
{
	if (s->nvariants < STATION_MAX_VARIANTS && q && *q)
		s->variants[s->nvariants++] = xstrdup(q);
}

/* Appends "key=id&..." for every candidate the taxonomy actually has; returns how many matched. */
static int resolve_n(struct sbuf *q, struct sbuf *names, const char *key, const char *const *cands, int ncands,
		     const struct es_tags *tags)
{
	int n = 0;
	for (int i = 0; i < ncands && cands[i]; i++) {
		const struct es_tag *t = tags ? es_tags_find(tags, cands[i]) : NULL;
		if (!t)
			continue;
		bool dup = false; /* two candidates can resolve to one tag via slugified names */
		char needle[256];
		snprintf(needle, sizeof needle, "%s=", key);
		for (const char *p = q->s; p && (p = strstr(p, needle)); p += strlen(needle)) {
			const char *v = p + strlen(needle);
			size_t vl = strcspn(v, "&");
			if (vl == strlen(t->id) && strncmp(v, t->id, vl) == 0)
				dup = true;
		}
		if (dup)
			continue;
		if (q->len)
			sb_putn(q, "&", 1);
		sb_puts(q, key);
		sb_putn(q, "=", 1);
		sb_urlenc(q, t->id);
		if (names->len)
			sb_puts(names, ", ");
		sb_puts(names, t->name);
		n++;
	}
	return n;
}

static int resolve(struct sbuf *q, struct sbuf *names, const char *key, const char *const *cands,
		   const struct es_tags *tags)
{
	return resolve_n(q, names, key, cands, 8, tags);
}

static void term_variant(struct station *s, const char *term)
{
	struct sbuf q = {0};
	sb_puts(&q, "term=");
	sb_urlenc(&q, term);
	add_variant(s, q.s);
	sb_free(&q);
}

bool station_for_option(struct station *s, const char *option_id, const struct es_tags *genres,
			const struct es_tags *moods)
{
	const struct option_def *o = option_find(option_id);
	if (!o)
		return false;
	memset(s, 0, sizeof(*s));
	set_kind(s, o->kind == OPT_PRESET ? "preset" : "genre");
	s->key = xstrdup(o->id);
	s->label = xstrdup(o->label);
	s->bpm_max = o->bpm_max;

	struct sbuf gq = {0}, gn = {0}, mq = {0}, mn = {0}, how = {0};
	int ng = resolve(&gq, &gn, "genre", o->genres, genres);
	int nm = resolve(&mq, &mn, "mood", o->moods, moods);
	const char *any = "filterBehaviour=anyOf";

	if (o->kind == OPT_PRESET) {
		/* genre AND mood first; then loosen */
		if (ng && nm) {
			struct sbuf b = {0};
			sb_printf(&b, "%s&%s&%s", gq.s, mq.s, any);
			add_variant(s, b.s);
			sb_free(&b);
		}
		if (nm) {
			struct sbuf b = {0};
			sb_printf(&b, "%s&%s", mq.s, any);
			add_variant(s, b.s);
			sb_free(&b);
		}
		if (ng) {
			struct sbuf b = {0};
			sb_printf(&b, "%s&%s", gq.s, any);
			add_variant(s, b.s);
			sb_free(&b);
		}
	} else {
		/* a genre choice uses its genres, or its moods if it's really a mood */
		struct sbuf *first_q = o->mood_first ? &mq : &gq, *second_q = o->mood_first ? &gq : &mq;
		int first_n = o->mood_first ? nm : ng, second_n = o->mood_first ? ng : nm;
		if (first_n) {
			struct sbuf b = {0};
			sb_printf(&b, "%s&%s", first_q->s, any);
			add_variant(s, b.s);
			sb_free(&b);
		}
		if (second_n) {
			struct sbuf b = {0};
			sb_printf(&b, "%s&%s", second_q->s, any);
			add_variant(s, b.s);
			sb_free(&b);
		}
	}
	term_variant(s, o->term);

	if (ng)
		sb_printf(&how, "genres: %s", gn.s);
	if (nm)
		sb_printf(&how, "%smoods: %s", how.len ? "; " : "", mn.s);
	if (!ng && !nm)
		sb_printf(&how, "text search \"%s\" (no matching Epidemic Sound genre or mood)", o->term);
	s->how = sb_take(&how);
	sb_free(&gq);
	sb_free(&gn);
	sb_free(&mq);
	sb_free(&mn);
	return true;
}

bool station_for_mood(struct station *s, const char *mood_id, const struct es_tags *moods)
{
	memset(s, 0, sizeof(*s));
	set_kind(s, "mood");
	const struct es_tag *t = moods ? es_tags_find(moods, mood_id) : NULL;
	s->key = xstrdup(t ? t->id : mood_id);
	s->label = xstrdup(t ? t->name : mood_id);
	struct sbuf q = {0};
	sb_puts(&q, "mood=");
	sb_urlenc(&q, s->key);
	add_variant(s, q.s);
	sb_free(&q);
	term_variant(s, s->label);
	struct sbuf how = {0};
	sb_printf(&how, "mood: %s", s->label);
	s->how = sb_take(&how);
	return true;
}

void station_for_search(struct station *s, const char *term)
{
	memset(s, 0, sizeof(*s));
	set_kind(s, "search");
	s->key = xstrdup(term);
	struct sbuf l = {0};
	sb_printf(&l, "\"%s\"", term);
	s->label = sb_take(&l);
	term_variant(s, term);
	s->how = xstrdup("text search");
}

void station_for_similar(struct station *s, const char *track_id, const char *title)
{
	memset(s, 0, sizeof(*s));
	set_kind(s, "similar");
	s->key = xstrdup(track_id);
	struct sbuf l = {0};
	sb_printf(&l, "Like \"%s\"", title ? title : "this song");
	s->label = sb_take(&l);
	s->how = xstrdup("Epidemic Sound similar tracks");
}

bool station_for_vibe(struct station *s, const struct vibe *v, const struct es_tags *genres, const struct es_tags *moods)
{
	memset(s, 0, sizeof(*s));
	set_kind(s, "vibe");
	s->key = xstrdup(v->id ? v->id : "draft");
	s->label = xstrdup(v->name ? v->name : "My vibe");
	vibe_bpm(v->tempo, &s->bpm_min, &s->bpm_max);
	struct sbuf how = {0};

	/* "sounds like": the outside tracks Epidemic Sound matched come first */
	for (int i = 0; i < v->next; i++) {
		struct sbuf q = {0};
		sb_puts(&q, "ext=");
		sb_urlenc(&q, v->ext[i]);
		add_variant(s, q.s);
		sb_free(&q);
	}
	if (v->like && *v->like) {
		if (v->next)
			sb_printf(&how, "sounds like %s", v->like);
		else if (str_eq(v->like, v->ext_for))
			sb_printf(&how, "sounds like %s: Epidemic Sound found no match", v->like);
		else
			sb_printf(&how, "sounds like %s: not matched yet", v->like);
	}

	struct sbuf gq = {0}, gn = {0}, mq = {0}, mn = {0};
	int ng = resolve_n(&gq, &gn, "genre", (const char *const *)v->styles, v->nstyles, genres);
	int nm = resolve_n(&mq, &mn, "mood", (const char *const *)v->moods, v->nmoods, moods);
	const char *any = "filterBehaviour=anyOf";
	if (ng && nm) {
		struct sbuf b = {0};
		sb_printf(&b, "%s&%s&%s", gq.s, mq.s, any);
		add_variant(s, b.s);
		sb_free(&b);
	}
	if (nm) {
		struct sbuf b = {0};
		sb_printf(&b, "%s&%s", mq.s, any);
		add_variant(s, b.s);
		sb_free(&b);
	}
	if (ng) {
		struct sbuf b = {0};
		sb_printf(&b, "%s&%s", gq.s, any);
		add_variant(s, b.s);
		sb_free(&b);
	}
	/* last resort: a text search built from what was picked */
	struct sbuf term = {0};
	const struct es_tag *t0 = v->nstyles && genres ? es_tags_find(genres, v->styles[0]) : NULL;
	const struct es_tag *m0 = v->nmoods && moods ? es_tags_find(moods, v->moods[0]) : NULL;
	if (t0)
		sb_puts(&term, t0->name);
	if (m0)
		sb_printf(&term, "%s%s", term.len ? " " : "", m0->name);
	if (!term.len)
		sb_puts(&term, v->nstyles ? v->styles[0] : v->nmoods ? v->moods[0] : "chill");
	for (size_t i = 0; i < term.len; i++)
		if (term.s[i] == '-')
			term.s[i] = ' ';
	term_variant(s, term.s);
	sb_free(&term);

	if (ng)
		sb_printf(&how, "%sstyles: %s", how.len ? "; " : "", gn.s);
	if (nm)
		sb_printf(&how, "%smoods: %s", how.len ? "; " : "", mn.s);
	if (!how.len)
		sb_puts(&how, "text search (nothing picked that Epidemic Sound has)");
	s->how = sb_take(&how);
	sb_free(&gq);
	sb_free(&gn);
	sb_free(&mq);
	sb_free(&mn);
	return true;
}

void station_for_favorites(struct station *s)
{
	memset(s, 0, sizeof(*s));
	set_kind(s, "favorites");
	s->key = xstrdup("favorites");
	s->label = xstrdup("Favorites");
	s->how = xstrdup("your saved songs");
}

char *station_page_path(const struct station *s, int variant, bool instrumental, int offset, int limit)
{
	struct sbuf p = {0};
	if (str_eq(s->kind, "similar")) {
		sb_puts(&p, "/v0/tracks/");
		sb_urlenc(&p, s->key);
		sb_printf(&p, "/similar?limit=%d", limit);
		return sb_take(&p);
	}
	if (variant < 0 || variant >= s->nvariants || strncmp(s->variants[variant], "ext=", 4) == 0)
		return NULL;
	bool is_term = strncmp(s->variants[variant], "term=", 5) == 0;
	sb_printf(&p, "/v0/tracks/search?%s&limit=%d&offset=%d&sort=%s&order=desc", s->variants[variant], limit,
		  offset, is_term ? "Relevance" : "Popularity");
	if (instrumental)
		sb_puts(&p, "&vocalType=NONE");
	return sb_take(&p);
}

/* ------------------------------------------------------------------ MCP candidates */

/* Epidemic Sound's mood names (main moods first). Only the ones the catalog answers to are kept. */
static const struct {
	const char *slug, *name;
	bool featured;
} known_moods[] = {
	{"epic", "Epic", true},
	{"happy", "Happy", true},
	{"dark", "Dark", true},
	{"relaxing", "Relaxing", true},
	{"suspense", "Suspense", true},
	{"dreamy", "Dreamy", true},
	{"energetic", "Energetic", true},
	{"mysterious", "Mysterious", true},
	{"laid-back", "Laid Back", true},
	{"sad", "Sad", true},
	{"hopeful", "Hopeful", true},
	{"scary", "Scary", true},
	{"angry", "Angry", false},
	{"busy-frantic", "Busy & Frantic", false},
	{"chasing", "Chasing", false},
	{"eccentric", "Eccentric", false},
	{"elegant", "Elegant", false},
	{"euphoric", "Euphoric", false},
	{"fear", "Fear", false},
	{"floating", "Floating", false},
	{"funny", "Funny", false},
	{"glamorous", "Glamorous", false},
	{"heavy-ponderous", "Heavy & Ponderous", false},
	{"marching", "Marching", false},
	{"peaceful", "Peaceful", false},
	{"quirky", "Quirky", false},
	{"restless", "Restless", false},
	{"romantic", "Romantic", false},
	{"running", "Running", false},
	{"sci-fi-space", "Sci-fi & Space", false},
	{"sentimental", "Sentimental", false},
	{"sexy", "Sexy", false},
	{"smooth", "Smooth", false},
	{"sneaking", "Sneaking", false},
	{"weird", "Weird", false},
};

static const struct {
	const char *slug, *name;
} pretty[] = {
	{"edm", "EDM"},
	{"lo-fi-hip-hop", "Lo-fi Hip Hop"},
	{"lofi-hip-hop", "Lo-fi Hip Hop"},
	{"lo-fi", "Lo-fi"},
	{"hip-hop", "Hip Hop"},
	{"drum-and-bass", "Drum and Bass"},
	{"heavy-ponderous", "Heavy & Ponderous"},
	{"sci-fi-space", "Sci-fi & Space"},
	{"busy-frantic", "Busy & Frantic"},
};

char *catalog_slug_name(const char *slug)
{
	for (size_t i = 0; i < vibe_style_count; i++)
		if (str_eq(vibe_styles[i].slug, slug))
			return xstrdup(vibe_styles[i].name);
	for (size_t i = 0; i < sizeof pretty / sizeof pretty[0]; i++)
		if (str_eq(pretty[i].slug, slug))
			return xstrdup(pretty[i].name);
	for (size_t i = 0; i < sizeof known_moods / sizeof known_moods[0]; i++)
		if (str_eq(known_moods[i].slug, slug))
			return xstrdup(known_moods[i].name);
	char *o = xstrdup(slug ? slug : "");
	bool start = true;
	for (char *p = o; *p; p++) {
		if (*p == '-')
			*p = ' ';
		if (start && *p >= 'a' && *p <= 'z')
			*p = (char)(*p - 'a' + 'A');
		start = *p == ' ';
	}
	return o;
}

static void add_unique(struct es_tags *l, const char *slug)
{
	if (!slug || !*slug)
		return;
	for (size_t i = 0; i < l->n; i++)
		if (str_eq(l->v[i].id, slug))
			return;
	char *name = catalog_slug_name(slug);
	es_tags_push(l, slug, name);
	free(name);
}

void catalog_mcp_candidates(struct es_tags *genres, struct es_tags *moods)
{
	for (size_t i = 0; i < sonora_option_count; i++)
		for (int k = 0; k < 8; k++)
			add_unique(genres, sonora_options[i].genres[k]);
	for (size_t i = 0; i < vibe_style_count; i++)
		add_unique(genres, vibe_styles[i].slug);
	for (size_t i = 0; i < sizeof known_moods / sizeof known_moods[0]; i++)
		add_unique(moods, known_moods[i].slug);
	for (size_t i = 0; i < sonora_option_count; i++)
		for (int k = 0; k < 8; k++)
			add_unique(moods, sonora_options[i].moods[k]);
}

bool catalog_mood_featured(const char *slug)
{
	for (size_t i = 0; i < sizeof known_moods / sizeof known_moods[0]; i++)
		if (str_eq(known_moods[i].slug, slug))
			return known_moods[i].featured;
	return false;
}
