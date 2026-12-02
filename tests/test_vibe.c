/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Vibes: parsing what the dock sends, saving, and turning a vibe into Epidemic Sound requests. */
#include "catalog.h"
#include "mcp.h"
#include "testutil.h"
#include "vibe.h"

static void test_parse(void)
{
	struct vibe v;
	CHECK(vibe_parse("{\"name\":\"  Late night \\u0007talk  \",\"like\":\" Juniper Vale \",\"styles\":[\"lo-fi-hip-hop\","
			 "\"BAD slug\",\"ambient\",\"ambient\",\"x\\\"y\"],\"moods\":[\"dreamy\"],\"tempo\":\"slow\",\"vocals\":true,"
			 "\"ext\":[\"41P6Tnd8KIHqON0QIydx6a\",\"not/valid\"],\"extFor\":\"Juniper Vale\",\"junk\":1}",
			 &v));
	CHECK_STR(v.name, "Late night talk");
	CHECK_STR(v.like, "Juniper Vale");
	CHECK(v.nstyles == 2 && !strcmp(v.styles[0], "lo-fi-hip-hop") && !strcmp(v.styles[1], "ambient"));
	CHECK(v.nmoods == 1 && v.tempo == TEMPO_SLOW && v.vocals);
	CHECK(v.next == 1 && !v.id);
	CHECK(!vibe_needs_match(&v)); /* already matched for this text */
	str_set(&v.like, "Ada Moon");
	CHECK(vibe_needs_match(&v));

	/* round trip */
	struct sbuf b = {0};
	vibe_json(&b, &v);
	struct vibe w;
	CHECK(vibe_parse(b.s, &w));
	CHECK(w.nstyles == 2 && w.tempo == TEMPO_SLOW && w.vocals && w.next == 1 && !strcmp(w.like, "Ada Moon"));
	sb_free(&b);
	vibe_free(&w);
	vibe_free(&v);

	CHECK(!vibe_parse("[1,2]", &v));
	vibe_free(&v);
	CHECK(vibe_parse("{}", &v) && !strcmp(v.name, "My vibe") && v.tempo == TEMPO_ANY && !v.vocals);
	vibe_free(&v);
	/* lists are capped */
	struct sbuf many = {0};
	sb_puts(&many, "{\"styles\":[");
	for (int i = 0; i < 40; i++)
		sb_printf(&many, "%s\"s%d\"", i ? "," : "", i);
	sb_puts(&many, "]}");
	CHECK(vibe_parse(many.s, &v) && v.nstyles == VIBE_PICKS);
	vibe_free(&v);
	sb_free(&many);

	int lo, hi;
	vibe_bpm(TEMPO_SLOW, &lo, &hi);
	CHECK(lo == 0 && hi == 100);
	vibe_bpm(TEMPO_MEDIUM, &lo, &hi);
	CHECK(lo == 90 && hi == 125);
	vibe_bpm(TEMPO_FAST, &lo, &hi);
	CHECK(lo == 120 && hi == 0);
	vibe_bpm(TEMPO_ANY, &lo, &hi);
	CHECK(lo == 0 && hi == 0);
}

static void test_list(void)
{
	struct vibes l = {0};
	vibes_seed(&l);
	CHECK(l.n == 3);
	CHECK(vibes_find(&l, "chatting") == 0 && vibes_find(&l, "cozy-indie") == 1 && vibes_find(&l, "gaming") == 2);
	const struct vibe *c = vibes_get(&l, "chatting");
	CHECK(c && c->tempo == TEMPO_SLOW && !c->vocals && c->nstyles >= 5);
	const struct vibe *ci = vibes_get(&l, "cozy-indie");
	CHECK(ci && ci->vocals && !ci->like && !vibe_needs_match(ci));
	CHECK(vibes_get(&l, "gaming")->tempo == TEMPO_FAST);
	CHECK(vibes_get(&l, "draft") == NULL);

	struct vibe v;
	vibe_parse("{\"name\":\"Study\",\"styles\":[\"ambient\"],\"tempo\":\"slow\"}", &v);
	int at = vibes_put(&l, &v);
	CHECK(at == 3 && l.v[3].id && l.v[3].id[0] == 'v' && strlen(l.v[3].id) == 9);
	char *id = xstrdup(l.v[3].id);
	/* replace by id */
	str_set(&v.id, id);
	str_set(&v.name, "Study (piano)");
	CHECK(vibes_put(&l, &v) == 3 && l.n == 4 && !strcmp(l.v[3].name, "Study (piano)"));
	/* "draft" never becomes a saved id */
	str_set(&v.id, "draft");
	at = vibes_put(&l, &v);
	CHECK(at == 4 && strcmp(l.v[4].id, "draft") != 0);
	vibe_free(&v);

	struct sbuf b = {0};
	vibes_json(&b, &l);
	struct vibes l2 = {0};
	CHECK(vibes_load(&l2, b.s) && l2.n == 5 && vibes_find(&l2, id) == 3);
	sb_free(&b);
	CHECK(vibes_remove(&l2, "cozy-indie") && l2.n == 4 && vibes_find(&l2, id) == 2 && !vibes_remove(&l2, "nope"));
	vibes_clear(&l2);
	free(id);

	/* full */
	while (l.n < VIBE_MAX) {
		vibe_parse("{\"name\":\"x\"}", &v);
		vibes_put(&l, &v);
		vibe_free(&v);
	}
	vibe_parse("{\"name\":\"one too many\"}", &v);
	CHECK(vibes_put(&l, &v) == -1 && l.n == VIBE_MAX);
	vibe_free(&v);
	vibes_clear(&l);
	CHECK(!vibes_load(&l, "not json") && !vibes_load(&l, "{}"));
}

static void test_station(void)
{
	struct es_tags g = {0}, m = {0};
	catalog_mcp_candidates(&g, &m);
	CHECK(es_tags_find(&g, "bedroom-pop") && es_tags_find(&g, "indie-folk") && es_tags_find(&g, "trap"));
	char *n = catalog_slug_name("bedroom-pop");
	CHECK_STR(n, "Bedroom Pop");
	free(n);

	struct vibe v;
	vibe_parse("{\"id\":\"cozy-indie\",\"name\":\"Cozy indie\",\"like\":\"Juniper Vale\",\"styles\":[\"bedroom-pop\","
		   "\"indie-folk\",\"not-a-genre\"],\"moods\":[\"dreamy\",\"laid-back\"],\"tempo\":\"slow\",\"vocals\":true,"
		   "\"ext\":[\"41P6Tnd8KIHqON0QIydx6a\",\"3iBgrkexCzVuPy4O9vx7Mf\"],\"extFor\":\"Juniper Vale\"}",
		   &v);
	struct station s;
	CHECK(station_for_vibe(&s, &v, &g, &m));
	CHECK_STR(s.kind, "vibe");
	CHECK_STR(s.key, "cozy-indie");
	CHECK_STR(s.label, "Cozy indie");
	CHECK(s.bpm_min == 0 && s.bpm_max == 100);
	CHECK(s.nvariants == 6); /* 2 sounds-like, both, moods, styles, text */
	CHECK_STR(s.variants[0], "ext=41P6Tnd8KIHqON0QIydx6a");
	CHECK(strstr(s.variants[2], "genre=bedroom-pop&genre=indie-folk&mood=dreamy&mood=laid-back") == s.variants[2]);
	CHECK(!strstr(s.variants[2], "not-a-genre"));
	CHECK_STR(s.variants[5], "term=Bedroom%20Pop%20Dreamy");
	CHECK(strstr(s.how, "sounds like Juniper Vale") && strstr(s.how, "styles: Bedroom Pop, Indie Folk") &&
	      strstr(s.how, "moods: Dreamy, Laid Back"));
	/* the partner API can't do "sounds like": no request path for it */
	CHECK(station_page_path(&s, 0, true, 0, 50) == NULL);
	char *path = station_page_path(&s, 2, true, 0, 50);
	CHECK(path && strstr(path, "genre=bedroom-pop"));
	free(path);

	/* MCP: sounds-like goes as an external id with the tempo / vocals filters, ordered by relevance */
	char *a = mcp_search_args(s.variants[0], false, s.bpm_min, s.bpm_max, 50, NULL);
	CHECK(strstr(a, "\"externalID\":{\"type\":\"SPOTIFY_TRACK\",\"id\":\"41P6Tnd8KIHqON0QIydx6a\"}") &&
	      strstr(a, "\"bpm\":{\"max\":100}") && strstr(a, "RELEVANCE") && !strstr(a, "\"term\"") && !strstr(a, "vocals"));
	free(a);
	struct station c;
	station_copy(&c, &s);
	CHECK(c.nvariants == 6 && c.bpm_max == 100);
	station_free(&c);
	station_free(&s);

	/* not matched yet / nothing found are said plainly */
	str_set(&v.ext_for, NULL);
	for (int i = 0; i < v.next; i++)
		free(v.ext[i]);
	v.next = 0;
	station_for_vibe(&s, &v, &g, &m);
	CHECK(strstr(s.how, "not matched yet") && strncmp(s.variants[0], "ext=", 4) != 0);
	station_free(&s);
	str_set(&v.ext_for, "Juniper Vale");
	station_for_vibe(&s, &v, &g, &m);
	CHECK(strstr(s.how, "found no match") != NULL);
	station_free(&s);
	vibe_free(&v);

	/* fast, medium */
	vibe_parse("{\"name\":\"Gaming\",\"styles\":[\"edm\"],\"tempo\":\"fast\"}", &v);
	station_for_vibe(&s, &v, &g, &m);
	CHECK(s.bpm_min == 120 && s.bpm_max == 0 && s.nvariants == 2);
	a = mcp_search_args(s.variants[0], true, s.bpm_min, s.bpm_max, 50, NULL);
	CHECK(strstr(a, "\"bpm\":{\"min\":120}") && strstr(a, "\"vocals\":false") && strstr(a, "POPULARITY"));
	free(a);
	station_free(&s);
	vibe_free(&v);

	/* nothing that exists: honest text search */
	vibe_parse("{\"name\":\"Odd\",\"styles\":[\"no-such-style\"]}", &v);
	station_for_vibe(&s, &v, &g, &m);
	CHECK(s.nvariants == 1 && !strcmp(s.variants[0], "term=no%20such%20style") && strstr(s.how, "text search"));
	station_free(&s);
	vibe_free(&v);
	es_tags_clear(&g);
	es_tags_clear(&m);

	/* SearchExternalReferences */
	char *ids[4];
	int got = mcp_parse_extrefs("{\"data\":{\"recordingsExternalReferences\":{\"nodes\":[{\"id\":\"41P6Tnd8KIHqON0QIydx6a\","
				    "\"type\":\"SPOTIFY_TRACK\"},{\"id\":\"x\",\"type\":\"OTHER\"},{\"id\":\"3iBgrkexCzVuPy4O9vx7Mf\","
				    "\"type\":\"SPOTIFY_TRACK\"},{\"id\":\"429NtPmr12aypzFH3FkN9l\",\"type\":\"SPOTIFY_TRACK\"}]}}}",
				    ids, 2);
	CHECK(got == 2 && !strcmp(ids[0], "41P6Tnd8KIHqON0QIydx6a") && !strcmp(ids[1], "3iBgrkexCzVuPy4O9vx7Mf"));
	for (int i = 0; i < got; i++)
		free(ids[i]);
	CHECK(mcp_parse_extrefs("{}", ids, 4) == 0);
	a = mcp_extrefs_args("Ada \"Moon\"", 2);
	CHECK_STR(a, "{\"term\":\"Ada \\\"Moon\\\"\",\"first\":2}");
	free(a);
}

int main(void)
{
	test_parse();
	test_list();
	test_station();
	DONE();
}
