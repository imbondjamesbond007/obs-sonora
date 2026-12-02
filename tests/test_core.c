/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pure logic: encoding helpers, PKCE, API parsing, genre/mood mapping. */
#include "api.h"
#include "catalog.h"
#include "sha256.h"
#include "testutil.h"
#include "util.h"

static void test_util(void)
{
	char *s = b64url_encode((const uint8_t *)"hello?", 6);
	CHECK_STR(s, "aGVsbG8_");
	free(s);
	s = b64url_encode((const uint8_t *)"ab", 2);
	CHECK_STR(s, "YWI");
	free(s);
	s = query_get("code=a%2Fb+c&state=xyz&e", "code");
	CHECK_STR(s, "a/b c");
	free(s);
	s = query_get("code=a&state=xyz&e", "state");
	CHECK_STR(s, "xyz");
	free(s);
	s = query_get("code=a&state=xyz&e", "e");
	CHECK_STR(s, "");
	free(s);
	CHECK(query_get("code=a", "cod") == NULL);
	s = url_decode("%zz%41", 6);
	CHECK_STR(s, "%zzA");
	free(s);
	CHECK(iso8601_to_unix("2022-12-22T11:01:48Z") == 1671706908);
	CHECK(iso8601_to_unix("2022-12-22T11:01:48.250Z") == 1671706908);
	CHECK(iso8601_to_unix("2022-12-22T12:01:48+01:00") == 1671706908);
	CHECK(iso8601_to_unix("garbage") == 0);
	struct sbuf b = {0};
	sb_json_str(&b, "a\"b\\c\n<d>\x01");
	CHECK_STR(b.s, "\"a\\\"b\\\\c\\n\\u003cd>\\u0001\"");
	sb_free(&b);
	sb_urlenc(&b, "lo-fi hip/hop&é");
	CHECK_STR(b.s, "lo-fi%20hip%2Fhop%26%C3%A9");
	sb_free(&b);
	char *slug = slugify("Lo-fi Hip Hop");
	CHECK_STR(slug, "lo-fi-hip-hop");
	free(slug);
	slug = slugify("Drum & Bass");
	CHECK_STR(slug, "drum-bass");
	free(slug);
}

static void test_pkce(void)
{
	uint8_t d[32];
	sha256("abc", 3, d);
	char *h = hex_encode(d, 32);
	CHECK_STR(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	free(h);
	char big[1000];
	memset(big, 'a', sizeof big);
	sha256(big, 1000, d); /* multi-block + padding into a second block */
	h = hex_encode(d, 32);
	CHECK_STR(h, "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");
	free(h);
	/* RFC 7636 appendix B */
	const uint8_t rnd[32] = {116, 24, 223, 180, 151, 153, 224, 37, 79, 250, 96, 125, 216, 173, 187, 186,
				 22, 212, 37, 77, 105, 214, 191, 240, 91, 88, 5, 88, 83, 132, 141, 121};
	char *v, *c;
	pkce_from_random(rnd, &v, &c);
	CHECK_STR(v, "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk");
	CHECK_STR(c, "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
	free(v);
	free(c);
}

static const char *TRACKS =
	"{\"tracks\":[{\"id\":\"t1\",\"mainArtists\":[\"Jobii\",\"baegel\"],\"featuredArtists\":[],\"title\":\"Meridian\","
	"\"bpm\":96,\"length\":3123,\"moods\":[{\"id\":\"laid-back\",\"name\":\"Laid Back\"}],"
	"\"genres\":[{\"id\":\"lo-fi-hip-hop\",\"name\":\"Lo-fi Hip Hop\",\"parent\":{\"id\":\"hip-hop\",\"name\":\"Hip Hop\"}}],"
	"\"images\":{\"default\":\"https://cdn/d.jpg\",\"XS\":\"https://cdn/xs.jpg\",\"M\":\"https://cdn/m.jpg\"},"
	"\"hasVocals\":false,\"isPreviewOnly\":false},"
	"{\"id\":\"t2\",\"title\":\"No Art\",\"mainArtists\":[]},"
	"{\"title\":\"missing id\"},"
	"{\"id\":\"t1\",\"title\":\"duplicate\"}],"
	"\"pagination\":{\"limit\":50,\"offset\":0,\"page\":1},\"links\":{\"next\":\"/v0/tracks?offset=50\"}}";

static void test_parse(void)
{
	struct es_tracks l = {0};
	CHECK(es_parse_tracks(TRACKS, &l));
	CHECK(l.n == 2);
	CHECK_STR(l.v[0].title, "Meridian");
	CHECK_STR(l.v[0].artists, "Jobii, baegel");
	CHECK_STR(l.v[0].genre, "Lo-fi Hip Hop");
	CHECK_STR(l.v[0].mood, "Laid Back");
	CHECK_STR(l.v[0].cover, "https://cdn/m.jpg");
	CHECK(l.v[0].bpm == 96 && !l.v[0].vocals);
	CHECK_STR(l.v[1].artists, "Epidemic Sound");
	CHECK(l.v[1].cover == NULL);

	/* SONORA's own saved format round-trips */
	struct sbuf b = {0};
	es_tracks_json(&b, &l);
	struct es_tracks back = {0};
	CHECK(es_parse_tracks(b.s, &back));
	CHECK(back.n == 2);
	CHECK_STR(back.v[0].artists, "Jobii, baegel");
	CHECK_STR(back.v[0].genre, "Lo-fi Hip Hop");
	CHECK_STR(back.v[0].cover, "https://cdn/m.jpg");
	sb_free(&b);
	es_tracks_clear(&back);
	es_tracks_clear(&l);
	CHECK(!es_parse_tracks("not json", &l));
	CHECK(!es_parse_tracks("{\"x\":1}", &l));

	struct es_tags g = {0}, m = {0};
	int next = 0;
	CHECK(es_parse_taxonomy("{\"genres\":[{\"id\":\"rock\",\"name\":\"Rock\"},{\"id\":\"hip-hop\",\"name\":\"Hip Hop\"}],"
				"\"pagination\":{\"limit\":20,\"offset\":0},\"links\":{\"next\":\"/v0/genres?offset=20\"}}",
				&g, &m, &next));
	CHECK(g.n == 2 && m.n == 0 && next == 20);
	CHECK(es_parse_taxonomy("{\"moods\":[{\"id\":\"epic\",\"name\":\"Epic\"}],\"links\":{\"next\":null}}", &g, &m, &next));
	CHECK(m.n == 1 && next == -1);
	CHECK(es_tags_find(&g, "hip-hop") != NULL);
	es_tags_clear(&g);
	es_tags_clear(&m);

	char *url = NULL;
	int64_t exp = 0;
	CHECK(es_parse_download("{\"url\":\"https://audiocdn/x.mp3\",\"expires\":\"2030-01-01T00:00:00Z\",\"stems\":[]}", &url, &exp));
	CHECK_STR(url, "https://audiocdn/x.mp3");
	CHECK(exp == 1893456000);
	free(url);
	CHECK(!es_parse_download("{\"error\":\"nope\"}", &url, &exp));

	char *at = NULL, *rt = NULL, *err = NULL;
	int ei = 0, rei = 0;
	CHECK(es_parse_token("{\"access_token\":\"A\",\"expires_in\":300,\"refresh_expires_in\":1800,\"refresh_token\":\"R\"}", &at,
			     &rt, &ei, &rei, &err));
	CHECK_STR(at, "A");
	CHECK_STR(rt, "R");
	CHECK(ei == 300 && rei == 1800);
	free(at);
	free(rt);
	CHECK(!es_parse_token("{\"error\":\"invalid_grant\",\"error_description\":\"Code not valid\"}", &at, &rt, &ei, &rei, &err));
	CHECK_STR(err, "Code not valid");
	free(err);
}

static void test_catalog(void)
{
	struct es_tags g = {0}, m = {0};
	es_tags_push(&g, "ambient", "Ambient");
	es_tags_push(&g, "lo-fi-hip-hop", "Lo-fi Hip Hop");
	es_tags_push(&g, "rock", "Rock");
	es_tags_push(&g, "orchestral", "Orchestral");
	es_tags_push(&m, "relaxing", "Relaxing");
	es_tags_push(&m, "laid-back", "Laid Back");
	es_tags_push(&m, "epic", "Epic");
	es_tags_push(&m, "suspense", "Suspense");

	struct station s;
	CHECK(station_for_option(&s, "mode-chill", &g, &m));
	CHECK_STR(s.kind, "preset");
	CHECK(s.nvariants == 4); /* both, moods, genres, term */
	CHECK_STR(s.variants[0], "genre=ambient&genre=lo-fi-hip-hop&mood=relaxing&mood=laid-back&filterBehaviour=anyOf");
	CHECK_STR(s.variants[1], "mood=relaxing&mood=laid-back&filterBehaviour=anyOf");
	CHECK_STR(s.variants[3], "term=lofi%20chill");
	CHECK(s.bpm_max == 95);
	CHECK(strstr(s.how, "Ambient") && strstr(s.how, "Relaxing"));
	char *path = station_page_path(&s, 0, true, 50, 50);
	CHECK(strstr(path, "/v0/tracks/search?genre=ambient") == path);
	CHECK(strstr(path, "&offset=50&") && strstr(path, "sort=Popularity") && strstr(path, "vocalType=NONE"));
	free(path);
	CHECK(station_page_path(&s, 9, true, 0, 50) == NULL);
	station_free(&s);

	/* a genre choice whose genres don't exist falls back to its moods, then text search */
	CHECK(station_for_option(&s, "suspense", &g, &m));
	CHECK_STR(s.variants[0], "mood=suspense&filterBehaviour=anyOf");
	CHECK_STR(s.variants[s.nvariants - 1], "term=suspense");
	station_free(&s);

	/* nothing resolves at all -> honest text search only */
	CHECK(station_for_option(&s, "comedy", &g, &m));
	CHECK(s.nvariants == 1);
	CHECK_STR(s.variants[0], "term=comedy");
	CHECK(strstr(s.how, "text search") != NULL);
	path = station_page_path(&s, 0, false, 0, 50);
	CHECK(strstr(path, "sort=Relevance") && !strstr(path, "vocalType"));
	free(path);
	station_free(&s);

	/* no taxonomy loaded yet */
	CHECK(station_for_option(&s, "rock", NULL, NULL));
	CHECK(s.nvariants == 1);
	station_free(&s);
	CHECK(!station_for_option(&s, "nope", &g, &m));

	CHECK(station_for_mood(&s, "epic", &m));
	CHECK_STR(s.label, "Epic");
	CHECK_STR(s.variants[0], "mood=epic");
	station_free(&s);

	station_for_similar(&s, "abc-1", "Meridian");
	path = station_page_path(&s, 0, true, 0, 30);
	CHECK_STR(path, "/v0/tracks/abc-1/similar?limit=30");
	free(path);
	CHECK_STR(s.label, "Like \"Meridian\"");
	struct station c;
	station_copy(&c, &s);
	CHECK_STR(c.key, "abc-1");
	station_free(&c);
	station_free(&s);

	station_for_search(&s, "boss fight");
	CHECK_STR(s.variants[0], "term=boss%20fight");
	station_free(&s);

	/* every option resolves to something with any taxonomy */
	for (size_t i = 0; i < sonora_option_count; i++) {
		CHECK(station_for_option(&s, sonora_options[i].id, &g, &m));
		CHECK(s.nvariants >= 1);
		station_free(&s);
	}
	es_tags_clear(&g);
	es_tags_clear(&m);
}

int main(void)
{
	test_util();
	test_pkce();
	test_parse();
	test_catalog();
	DONE();
}
