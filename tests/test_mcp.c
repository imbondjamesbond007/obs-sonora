/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Epidemic Sound MCP client: message framing, tool results and the Recording -> song mapping.
   The sample answers are shaped exactly like the live server's. */
#include "catalog.h"
#include "mcp.h"
#include "testutil.h"
#include "util.h"

static const char *SEARCH =
	"{\"data\":{\"recordings\":{\"nodes\":[{\"recording\":{\"id\":\"0c772ec8-42e4-4a54-8aea-1ed3a7a1396d\",\"title\":\"Unseen\","
	"\"coverArtUrl\":\"https://cdn.epidemicsound.com/release-cover-images/d5c0cf03-7970-41e7-9bc5-56b060086865/3000x3000.png\","
	"\"bpm\":118,\"audioFile\":{\"durationInMilliseconds\":210500,\"waveformUrl\":\"w\",\"lqmp3Url\":\"l\"},"
	"\"credits\":[{\"role\":\"MAIN_ARTIST\",\"artist\":{\"id\":\"1\",\"name\":\"Elin Piel\",\"slug\":\"elin-piel\"}},"
	"{\"role\":\"COMPOSER\",\"artist\":{\"id\":\"2\",\"name\":\"Elin Borgvall Piel\",\"slug\":\"x\"}}],"
	"\"stems\":[{\"type\":\"BASS\",\"audioFile\":{\"waveformUrl\":\"w\",\"lqmp3Url\":\"l\"}}],"
	"\"tags\":[{\"displayName\":\"ambient\",\"dimension\":{\"name\":\"genre\"}},"
	"{\"displayName\":\"concerned\",\"dimension\":{\"name\":\"mood advanced\"}},"
	"{\"displayName\":\"electronic\",\"dimension\":{\"name\":\"genre\"}},"
	"{\"displayName\":\"no vocals\",\"dimension\":{\"name\":\"vocal type\"}},"
	"{\"displayName\":\"restless\",\"dimension\":{\"name\":\"mood\"}}]}},"
	"{\"recording\":{\"id\":\"f2ef445c-7131-47ef-9811-9ff252d0d872\",\"title\":\"With You (Harrison First Rework)\","
	"\"coverArtUrl\":\"https://cdn.epidemicsound.com/release-cover-images/f63c/3000x3000.png\",\"bpm\":132,"
	"\"credits\":[{\"role\":\"PRODUCER\",\"artist\":{\"name\":\"Harrison First\"}},"
	"{\"role\":\"MAIN_ARTIST\",\"artist\":{\"name\":\"LeDorean\"}},{\"role\":\"COMPOSER\",\"artist\":{\"name\":\"M W\"}},"
	"{\"role\":\"MAIN_ARTIST\",\"artist\":{\"name\":\"Harrison First\"}},{\"role\":\"MAIN_ARTIST\",\"artist\":{\"name\":\"LeDorean\"}}],"
	"\"stems\":[],\"tags\":[{\"displayName\":\"beats\",\"dimension\":{\"name\":\"production genre\"}},"
	"{\"displayName\":\"uk garage\",\"dimension\":{\"name\":\"genre\"}},{\"displayName\":\"vocal presence\",\"dimension\":{\"name\":\"vocal type\"}},"
	"{\"displayName\":\"heavy & ponderous\",\"dimension\":{\"name\":\"mood\"}}]}}],"
	"\"meta\":{\"total\":26},\"pageInfo\":{\"hasNextPage\":true,\"endCursor\":\"eyJPZmZzZXQiOjEsIkxpbWl0IjoxfQ\"}}}}";

static const char *SIMILAR =
	"{\"data\":{\"recording\":{\"similarRecordings\":{\"nodes\":[{\"id\":\"aaa\",\"title\":\"Near\",\"bpm\":90,"
	"\"coverArtUrl\":\"https://cdn.epidemicsound.com/release-cover-images/q/3000x3000.png\",\"credits\":[{\"role\":\"COMPOSER\","
	"\"artist\":{\"name\":\"Only Composer\"}}],\"stems\":[{\"type\":\"VOCALS\"}],\"tags\":[{\"displayName\":\"cinematic\","
	"\"dimension\":{\"name\":\"production genre\"}},{\"displayName\":\"epic\",\"dimension\":{\"name\":\"mood advanced\"}}]}],"
	"\"pageInfo\":{\"hasNextPage\":false,\"endCursor\":null}}}}}";

static void test_http_helpers(void)
{
	struct http_resp r = {0};
	r.headers = xstrdup("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nmcp-session-id:   abc-123  \r\nX: y\r\n\r\n");
	char v[64];
	CHECK(http_resp_header(&r, "Mcp-Session-Id", v, sizeof v));
	CHECK_STR(v, "abc-123");
	CHECK(http_resp_header(&r, "content-type", v, sizeof v));
	CHECK_STR(v, "text/event-stream");
	CHECK(!http_resp_header(&r, "Mcp-Session", v, sizeof v));
	char tiny[4];
	CHECK(http_resp_header(&r, "X", tiny, sizeof tiny) && !strcmp(tiny, "y"));
	http_resp_free(&r);
	CHECK(!http_resp_header(&r, "X", v, sizeof v));

	const char *note = "event: message\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{}}\n\n";
	CHECK(!http_sse_has_response(note, strlen(note)));
	const char *partial = "event: message\ndata: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{}}\n";
	CHECK(!http_sse_has_response(partial, strlen(partial))); /* event not finished yet */
	const char *done = "event: message\r\ndata: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{}}\r\n\r\n";
	CHECK(http_sse_has_response(done, strlen(done)));
	const char *split = "data: {\"jsonrpc\":\"2.0\",\ndata: \"id\":3,\"error\":{}}\n\n";
	CHECK(http_sse_has_response(split, strlen(split)));
	struct sbuf both = {0};
	sb_puts(&both, note);
	sb_puts(&both, "data: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"content\":[]}}\n\n");
	CHECK(http_sse_has_response(both.s, both.len));
	sb_free(&both);
}

static void test_extract(void)
{
	const char *json = "{\"jsonrpc\":\"2.0\",\"id\":4,\"result\":{\"protocolVersion\":\"2025-03-26\"}}";
	cJSON *m = mcp_extract(json, strlen(json), "application/json", 4);
	CHECK(m && cJSON_GetObjectItemCaseSensitive(m, "result"));
	cJSON_Delete(m);

	const char *sse = "event: message\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\",\"params\":{}}\n\n"
			  "id: 9\nevent: message\ndata: {\"jsonrpc\":\"2.0\",\"id\":7,\n"
			  "data: \"result\":{\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}}\n\n";
	m = mcp_extract(sse, strlen(sse), "text/event-stream; charset=utf-8", 7);
	CHECK(m && cJSON_GetObjectItemCaseSensitive(m, "result"));
	cJSON_Delete(m);
	CHECK(mcp_extract(sse, strlen(sse), "text/event-stream", 8) == NULL); /* not our id */
	/* no trailing blank line, no content type */
	const char *bare = "data: {\"jsonrpc\":\"2.0\",\"id\":2,\"error\":{\"code\":-32602,\"message\":\"bad\"}}";
	m = mcp_extract(bare, strlen(bare), NULL, 2);
	CHECK(m && cJSON_GetObjectItemCaseSensitive(m, "error"));
	cJSON_Delete(m);
	const char *batch = "[{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}},{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"x\":1}}]";
	m = mcp_extract(batch, strlen(batch), "application/json", 2);
	CHECK(m && cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(m, "result"), "x"));
	cJSON_Delete(m);
	CHECK(mcp_extract("<html>", 6, "text/html", 1) == NULL);
	CHECK(mcp_extract("", 0, NULL, 1) == NULL);
}

static int result_of(const char *msg_json, char **out, char **err, int *ra)
{
	cJSON *m = cJSON_Parse(msg_json);
	*out = NULL;
	*err = NULL;
	*ra = 0;
	int st = mcp_tool_result(m, out, err, ra);
	cJSON_Delete(m);
	return st;
}

static void test_tool_result(void)
{
	char *out, *err;
	int ra;
	CHECK(result_of("{\"id\":1,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"{\\\"data\\\":{\\\"a\\\":1}}\"}],\"isError\":false}}",
			&out, &err, &ra) == 200);
	CHECK_STR(out, "{\"data\":{\"a\":1}}");
	free(out);
	free(err);

	CHECK(result_of("{\"id\":1,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"{\\\"errors\\\":[{\\\"message\\\":\\\"Downloads "
			"are temporarily unavailable\\\",\\\"extensions\\\":{\\\"code\\\":\\\"RETRY_LATER\\\",\\\"retryAfterSeconds\\\":7}}],"
			"\\\"data\\\":null}\"}],\"isError\":true}}",
			&out, &err, &ra) == 503);
	CHECK(!out && ra == 7);
	CHECK_STR(err, "Downloads are temporarily unavailable");
	free(err);

	CHECK(result_of("{\"id\":1,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"Unauthorized: invalid API key\"}],\"isError\":true}}",
			&out, &err, &ra) == 401);
	CHECK_STR(err, "Unauthorized: invalid API key");
	free(err);

	/* GraphQL errors without isError, and with no data */
	CHECK(result_of("{\"id\":1,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"{\\\"errors\\\":[{\\\"message\\\":\\\"nope\\\","
			"\\\"extensions\\\":{\\\"code\\\":\\\"FORBIDDEN\\\"}}],\\\"data\\\":{\\\"recordingDownload\\\":null}}\"}]}}",
			&out, &err, &ra) == 403);
	free(err);
	/* partial data with errors still counts */
	CHECK(result_of("{\"id\":1,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"{\\\"errors\\\":[{\\\"message\\\":\\\"minor\\\"}],"
			"\\\"data\\\":{\\\"recordings\\\":{\\\"nodes\\\":[]}}}\"}]}}",
			&out, &err, &ra) == 200);
	free(out);
	free(err);

	CHECK(result_of("{\"id\":1,\"error\":{\"code\":-32602,\"message\":\"Unknown tool: Foo\"}}", &out, &err, &ra) == 400);
	CHECK_STR(err, "Unknown tool: Foo");
	free(err);
	/* structured content when there's no text */
	CHECK(result_of("{\"id\":1,\"result\":{\"content\":[],\"structuredContent\":{\"data\":{\"b\":2}}}}", &out, &err, &ra) == 200);
	CHECK_STR(out, "{\"data\":{\"b\":2}}");
	free(out);
	free(err);
	CHECK(result_of("{\"id\":1}", &out, &err, &ra) == 502);
	free(err);
}

static void test_recordings(void)
{
	struct es_tracks l = {0};
	char *cur = NULL;
	bool more = false;
	CHECK(mcp_parse_recordings(SEARCH, &l, &cur, &more));
	CHECK(l.n == 2 && more);
	CHECK_STR(cur, "eyJPZmZzZXQiOjEsIkxpbWl0IjoxfQ");
	free(cur);
	if (l.n == 2) {
		const struct es_track *a = &l.v[0], *b = &l.v[1];
		CHECK_STR(a->id, "0c772ec8-42e4-4a54-8aea-1ed3a7a1396d");
		CHECK_STR(a->title, "Unseen");
		CHECK_STR(a->artists, "Elin Piel"); /* composers aren't listed as the artist */
		CHECK_STR(a->genre, "Ambient");
		CHECK_STR(a->mood, "Restless"); /* main mood, not an "advanced" one */
		CHECK(a->bpm == 118 && !a->vocals);
		CHECK_STR(a->cover, "https://cdn.epidemicsound.com/release-cover-images/d5c0cf03-7970-41e7-9bc5-56b060086865/300x300.jpg");
		CHECK_STR(b->artists, "LeDorean, Harrison First");
		CHECK_STR(b->genre, "Uk Garage");
		CHECK_STR(b->mood, "Heavy & Ponderous");
		CHECK(b->vocals);
	}
	es_tracks_clear(&l);
	CHECK(mcp_parse_total(SEARCH) == 26);

	CHECK(mcp_parse_recordings(SIMILAR, &l, &cur, &more));
	CHECK(l.n == 1 && !more && !cur);
	if (l.n) {
		CHECK_STR(l.v[0].artists, "Only Composer");
		CHECK_STR(l.v[0].genre, "Cinematic"); /* production genre when there's no genre */
		CHECK_STR(l.v[0].mood, "Epic");
		CHECK(l.v[0].vocals); /* from the stems */
	}
	es_tracks_clear(&l);
	CHECK(!mcp_parse_recordings("{\"data\":{}}", &l, NULL, NULL) && l.n == 0);
	CHECK(!mcp_parse_recordings("not json", &l, NULL, NULL));
	CHECK(mcp_parse_recordings("{\"data\":{\"recordings\":{\"nodes\":[{\"recording\":{\"title\":\"no id\"}}]}}}", &l, NULL, NULL));
	CHECK(l.n == 0);
	CHECK(mcp_parse_total("{\"data\":{\"recordings\":{\"nodes\":[],\"meta\":{\"total\":0}}}}") == 0);
	CHECK(mcp_parse_total("{}") == -1);
}

static void test_download(void)
{
	char *url;
	int64_t exp;
	int64_t now = unix_now();
	char body[512];
	snprintf(body, sizeof body,
		 "{\"data\":{\"recordingDownload\":{\"assetUrl\":\"https://audiocdn.epidemicsound.com/audiofiles/mp3/x.mp3?exp=%lld&key_id=k&signature=s\"}}}",
		 (long long)now + 600);
	CHECK(mcp_parse_download(body, &url, &exp));
	CHECK(url && strstr(url, "signature=s") && exp == now + 600);
	free(url);
	CHECK(mcp_parse_download("{\"data\":{\"recordingDownload\":{\"assetUrl\":\"https://a.test/y.mp3\"}}}", &url, &exp));
	CHECK(exp > now && exp <= now + 600); /* no expiry given: assume a short life */
	free(url);
	CHECK(!mcp_parse_download("{\"data\":{\"recordingDownload\":null}}", &url, &exp) && !url);
	CHECK(!mcp_parse_download("{\"data\":{\"recordingDownload\":{\"assetUrl\":\"http://insecure/x\"}}}", &url, &exp));
}

static void test_args(void)
{
	char *a = mcp_search_args("genre=ambient&genre=lo-fi-hip-hop&mood=laid-back&filterBehaviour=anyOf", true, 0, 95, 50, NULL);
	cJSON *j = cJSON_Parse(a);
	const cJSON *f = cJSON_GetObjectItemCaseSensitive(j, "filter");
	const cJSON *tx = cJSON_GetObjectItemCaseSensitive(f, "taxonomySlugs");
	CHECK_STR(cJSON_GetObjectItemCaseSensitive(tx, "matchType")->valuestring, "ANY");
	CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(tx, "values")) == 2);
	CHECK_STR(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(f, "moodSlugs"), "values"), 0)->valuestring,
		  "laid-back");
	CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(f, "vocals")));
	CHECK(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(f, "bpm"), "max")->valueint == 95);
	CHECK(!cJSON_GetObjectItemCaseSensitive(j, "query") && !cJSON_GetObjectItemCaseSensitive(j, "after"));
	CHECK_STR(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(j, "sort"), "by")->valuestring, "POPULARITY");
	CHECK(cJSON_GetObjectItemCaseSensitive(j, "first")->valueint == 50);
	cJSON_Delete(j);
	free(a);

	a = mcp_search_args("term=boss%20fight%20%26%20%22chase%22", false, 0, 0, 30, "CUR==");
	j = cJSON_Parse(a);
	CHECK_STR(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(j, "query"), "term")->valuestring,
		  "boss fight & \"chase\"");
	CHECK(!cJSON_GetObjectItemCaseSensitive(j, "filter"));
	CHECK_STR(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(j, "sort"), "by")->valuestring, "RELEVANCE");
	CHECK_STR(cJSON_GetObjectItemCaseSensitive(j, "after")->valuestring, "CUR==");
	cJSON_Delete(j);
	free(a);

	a = mcp_lookup_args("abc\"d");
	CHECK_STR(a, "{\"first\":1,\"filter\":{\"recordingIDs\":[\"abc\\\"d\"]}}");
	free(a);
	a = mcp_similar_args("id1", 50, "c2");
	CHECK_STR(a, "{\"id\":\"id1\",\"first\":50,\"after\":\"c2\"}");
	free(a);
	a = mcp_download_args("id1");
	CHECK_STR(a, "{\"id\":\"id1\",\"options\":{\"fileType\":\"MP3\",\"stemType\":\"FULL\"}}");
	free(a);
	a = mcp_probe_args("heavy-ponderous", true);
	CHECK_STR(a, "{\"first\":1,\"filter\":{\"moodSlugs\":{\"matchType\":\"ANY\",\"values\":[\"heavy-ponderous\"]}}}");
	free(a);
	a = mcp_probe_args("edm", false);
	CHECK(strstr(a, "taxonomySlugs") != NULL);
	free(a);
}

static void test_misc(void)
{
	char *u = mcp_cover_url("https://cdn.epidemicsound.com/release-cover-images/d5c0/3000x3000.png", MCP_COVER);
	CHECK_STR(u, "https://cdn.epidemicsound.com/release-cover-images/d5c0/300x300.jpg");
	free(u);
	u = mcp_cover_url("https://cdn.test/a/300x300.jpg?v=2", MCP_COVER_FALLBACK);
	CHECK_STR(u, "https://cdn.test/a/3000x3000.jpg?v=2");
	free(u);
	CHECK(mcp_cover_url("https://cdn.test/a/cover.png", MCP_COVER) == NULL);
	CHECK(mcp_cover_url("https://cdn.test/a/x3000.png", MCP_COVER) == NULL);
	CHECK(mcp_cover_url(NULL, MCP_COVER) == NULL);
	/* a cover in another form is kept as it is */
	struct es_tracks one = {0};
	CHECK(mcp_parse_recordings("{\"data\":{\"recordings\":{\"nodes\":[{\"recording\":{\"id\":\"x\",\"title\":\"t\","
				   "\"coverArtUrl\":\"https://img.test/cover.webp\"}}]}}}", &one, NULL, NULL));
	CHECK(one.n == 1 && one.n && !strcmp(one.v[0].cover, "https://img.test/cover.webp"));
	es_tracks_clear(&one);
	char *t = mcp_title_case("lo-fi hip hop");
	CHECK_STR(t, "Lo-fi Hip Hop");
	free(t);
	t = mcp_title_case("sci-fi & space");
	CHECK_STR(t, "Sci-fi & Space");
	free(t);

	/* MCP candidates: every option slug plus Epidemic Sound's moods, once each, with readable names */
	struct es_tags g = {0}, m = {0};
	catalog_mcp_candidates(&g, &m);
	CHECK(g.n > 20 && m.n > 30);
	const struct es_tag *x = es_tags_find(&g, "lo-fi-hip-hop");
	CHECK(x && !strcmp(x->name, "Lo-fi Hip Hop"));
	x = es_tags_find(&m, "heavy-ponderous");
	CHECK(x && !strcmp(x->name, "Heavy & Ponderous"));
	CHECK(es_tags_find(&g, "edm") && !strcmp(es_tags_find(&g, "edm")->name, "EDM"));
	size_t dups = 0;
	for (size_t i = 0; i < g.n; i++)
		for (size_t k = i + 1; k < g.n; k++)
			dups += !strcmp(g.v[i].id, g.v[k].id);
	CHECK(dups == 0);
	CHECK(catalog_mood_featured("epic") && !catalog_mood_featured("weird"));

	/* a mode built from them turns into a real MCP filter */
	struct station s;
	CHECK(station_for_option(&s, "mode-horror", &g, &m));
	CHECK(s.nvariants >= 3 && strstr(s.how, "Horror") && strstr(s.how, "Suspense"));
	char *a = mcp_search_args(s.variants[0], true, s.bpm_min, s.bpm_max, 50, NULL);
	CHECK(strstr(a, "\"taxonomySlugs\"") && strstr(a, "\"horror\"") && strstr(a, "\"moodSlugs\"") && strstr(a, "\"suspense\""));
	CHECK(!strstr(a, "\"bpm\"")); /* no tempo limit on horror */
	free(a);
	a = mcp_search_args(s.variants[s.nvariants - 1], true, s.bpm_min, s.bpm_max, 50, NULL); /* the last resort is a text search */
	CHECK(strstr(a, "\"term\":\"horror suspense\"") != NULL);
	free(a);
	station_free(&s);

	/* Chill mode is calm: lo-fi/ambient, relaxing moods, slow, and nothing as broad as "beats" */
	CHECK(station_for_option(&s, "mode-chill", &g, &m));
	CHECK(s.bpm_max == 95 && !strstr(s.variants[0], "genre=beats") && !strstr(s.variants[0], "chillout"));
	CHECK(strstr(s.variants[0], "genre=lo-fi-hip-hop") && strstr(s.variants[0], "mood=relaxing") &&
	      strstr(s.variants[0], "mood=peaceful"));
	struct station c;
	station_copy(&c, &s);
	CHECK(c.bpm_max == 95);
	a = mcp_search_args(c.variants[0], true, c.bpm_min, c.bpm_max, 50, NULL);
	CHECK(strstr(a, "\"bpm\":{\"max\":95}") && strstr(a, "\"vocals\":false"));
	free(a);
	station_free(&c);
	station_free(&s);
	es_tags_clear(&g);
	es_tags_clear(&m);
}

int main(void)
{
	test_http_helpers();
	test_extract();
	test_tool_result();
	test_recordings();
	test_download();
	test_args();
	test_misc();
	DONE();
}
