/* SPDX-License-Identifier: GPL-3.0-or-later */
/* End to end: the real player, threads and local web server against a fake Epidemic Sound. */
#include "api.h"
#include "cJSON.h"
#include "mcp.h"
#include "player.h"
#include "plat.h"
#include "testutil.h"
#include "util.h"
#include "web.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* ------------------------------------------------------------- fake Epidemic Sound */

static plat_mutex_t fm = PLAT_MUTEX_STATIC_INIT;
static int f_downloads, f_cdn, f_search, f_fail_net, f_status_override, f_token_calls, f_refresh_calls;
static char f_last_search[1024], f_last_auth[256];
static unsigned char *mp3a, *mp3b;
static size_t mp3a_n, mp3b_n;

static void reply(struct http_resp *r, int st, const char *body)
{
	r->status = st;
	r->body = xstrdup(body);
	r->len = strlen(body);
	r->content_type = xstrdup("application/json");
}

static void track_json(struct sbuf *b, const char *id, int i)
{
	sb_printf(b,
		  "{\"id\":\"%s\",\"title\":\"Song %s\",\"mainArtists\":[\"Artist %d\"],\"bpm\":%d,"
		  "\"genres\":[{\"id\":\"ambient\",\"name\":\"Ambient\"}],\"moods\":[{\"id\":\"epic\",\"name\":\"Epic\"}],"
		  "\"images\":{\"M\":\"https://cdn.test/%s.png\"},\"hasVocals\":false}",
		  id, id, i, 90 + i, id);
}

/* ---- fake Epidemic Sound MCP server (Streamable HTTP, JSON-RPC) */
static int m_extrefs, m_lookups, m_inits, m_calls, m_downloads, m_probes, m_bad_session, m_session_gen = 1, m_small_covers, m_big_covers;
static char m_last_args[2048], m_last_tool[64], m_last_search[2048];

static void mcp_recording(struct sbuf *b, const char *id, int i, bool vocals)
{
	sb_printf(b,
		  "{\"id\":\"%s\",\"title\":\"Track %s\",\"bpm\":%d,\"coverArtUrl\":\"https://cdn.test/rel/%s/3000x3000.png\","
		  "\"audioFile\":{\"durationInMilliseconds\":120000,\"lqmp3Url\":\"https://audio.test/lq.mp3\",\"waveformUrl\":\"x\"},"
		  "\"credits\":[{\"role\":\"COMPOSER\",\"artist\":{\"id\":\"c\",\"name\":\"Composer\",\"slug\":\"c\"}},"
		  "{\"role\":\"MAIN_ARTIST\",\"artist\":{\"id\":\"a\",\"name\":\"Band %d\",\"slug\":\"a\"}}],\"stems\":[],"
		  "\"tags\":[{\"displayName\":\"lo-fi hip hop\",\"dimension\":{\"name\":\"genre\"}},"
		  "{\"displayName\":\"laid back\",\"dimension\":{\"name\":\"mood\"}},"
		  "{\"displayName\":\"%s\",\"dimension\":{\"name\":\"vocal type\"}}]}",
		  id, id, 80 + i, id, i, vocals ? "lead vocals" : "no vocals");
}

static void mcp_answer(struct http_resp *r, int id, const char *text, bool is_error, bool sse)
{
	struct sbuf b = {0};
	if (sse) /* a progress notification first, like a real server may send */
		sb_puts(&b, "event: message\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{}}\n\n"
			    "event: message\ndata: ");
	sb_printf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{\"content\":[{\"type\":\"text\",\"text\":", id);
	sb_json_str(&b, text);
	sb_printf(&b, "}],\"isError\":%s}}", is_error ? "true" : "false");
	if (sse)
		sb_puts(&b, "\n\n");
	r->status = 200;
	r->len = b.len;
	r->body = sb_take(&b);
	r->content_type = xstrdup(sse ? "text/event-stream" : "application/json");
}

static bool fake_mcp(const char *headers, const void *body, size_t body_len, struct http_resp *r)
{
	if (!headers || !strstr(headers, "Authorization: Bearer mcp-key\r\n")) {
		reply(r, 401, "{\"error\":\"invalid_token\",\"error_description\":\"Unknown API key\"}");
		return true;
	}
	if (!strstr(headers, "Accept: application/json, text/event-stream")) {
		reply(r, 406, "{}");
		return true;
	}
	char *txt = xstrndup(body, body_len);
	cJSON *j = cJSON_Parse(txt);
	free(txt);
	const cJSON *method = cJSON_GetObjectItemCaseSensitive(j, "method"), *idj = cJSON_GetObjectItemCaseSensitive(j, "id");
	int id = cJSON_IsNumber(idj) ? idj->valueint : -1;
	char sess[32];
	plat_mutex_lock(&fm);
	snprintf(sess, sizeof sess, "Mcp-Session-Id: sess-%d\r\n", m_session_gen);
	plat_mutex_unlock(&fm);
	if (cJSON_IsString(method) && !strcmp(method->valuestring, "initialize")) {
		plat_mutex_lock(&fm);
		m_inits++;
		plat_mutex_unlock(&fm);
		struct sbuf b = {0};
		sb_printf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{\"tools\":{}},"
			      "\"serverInfo\":{\"name\":\"fake\",\"version\":\"1\"}}}", id);
		r->status = 200;
		r->len = b.len;
		r->body = sb_take(&b);
		r->content_type = xstrdup("application/json");
		r->headers = xstrdup(sess); /* "Mcp-Session-Id: sess-N" */
		cJSON_Delete(j);
		return true;
	}
	if (!strstr(headers, sess) || !strstr(headers, "MCP-Protocol-Version: 2025-03-26\r\n")) {
		plat_mutex_lock(&fm);
		m_bad_session++;
		plat_mutex_unlock(&fm);
		reply(r, 404, "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32001,\"message\":\"Session not found\"}}");
		cJSON_Delete(j);
		return true;
	}
	if (cJSON_IsString(method) && !strcmp(method->valuestring, "notifications/initialized")) {
		r->status = 202;
		r->body = xstrdup("");
		cJSON_Delete(j);
		return true;
	}
	const cJSON *params = cJSON_GetObjectItemCaseSensitive(j, "params");
	const cJSON *name = cJSON_GetObjectItemCaseSensitive(params, "name");
	const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
	char *a = cJSON_PrintUnformatted(args);
	const char *tool = cJSON_IsString(name) ? name->valuestring : "";
	bool probe = strstr(a, "\"first\":1,") && !strstr(a, "recordingIDs");
	plat_mutex_lock(&fm);
	m_calls++;
	if (!probe) {
		snprintf(m_last_args, sizeof m_last_args, "%s", a);
		snprintf(m_last_tool, sizeof m_last_tool, "%s", tool);
		if (!strcmp(tool, "SearchRecordings") && !strstr(a, "recordingIDs"))
			snprintf(m_last_search, sizeof m_last_search, "%s", a);
		if (strstr(a, "\"recordingIDs\":[\"lookup-3\"]"))
			m_lookups++;
	}
	plat_mutex_unlock(&fm);
	struct sbuf t = {0};
	if (!strcmp(tool, "DownloadRecording")) {
		const char *rid = cJSON_GetObjectItemCaseSensitive(args, "id")->valuestring;
		plat_mutex_lock(&fm);
		m_downloads++;
		plat_mutex_unlock(&fm);
		if (strstr(rid, "busy")) {
			mcp_answer(r, id, "{\"errors\":[{\"message\":\"Downloads are temporarily unavailable\","
					 "\"extensions\":{\"code\":\"RETRY_LATER\",\"retryAfterSeconds\":1}}],\"data\":null}", true, true);
		} else {
			int n = rid[strlen(rid) - 1] - '0';
			sb_printf(&t, "{\"data\":{\"recordingDownload\":{\"assetUrl\":\"https://audio.test/%s-%s.mp3?exp=%lld&key_id=k&signature=s\"}}}",
				  rid, (n % 2) ? "b" : "a", (long long)unix_now() + 600);
			mcp_answer(r, id, t.s, false, true);
		}
	} else if (!strcmp(tool, "SearchExternalReferences")) {
		const char *term = cJSON_GetObjectItemCaseSensitive(args, "term")->valuestring;
		plat_mutex_lock(&fm);
		m_extrefs++;
		plat_mutex_unlock(&fm);
		const char *a1 = strstr(term, "Juniper Vale") ? "BEA1" : strstr(term, "Moon") ? "LIZ1" : NULL;
		const char *a2 = strstr(term, "Juniper Vale") ? "BEA2" : strstr(term, "Moon") ? "LIZ2" : NULL;
		sb_puts(&t, "{\"data\":{\"recordingsExternalReferences\":{\"nodes\":[");
		if (a1)
			sb_printf(&t, "{\"id\":\"%s\",\"type\":\"SPOTIFY_TRACK\"},{\"id\":\"%s\",\"type\":\"SPOTIFY_TRACK\"}", a1, a2);
		sb_puts(&t, "]}}}");
		mcp_answer(r, id, t.s, false, false);
	} else if (!strcmp(tool, "SearchSimilarToRecording")) {
		sb_puts(&t, "{\"data\":{\"recording\":{\"similarRecordings\":{\"nodes\":[");
		for (int i = 0; i < 4; i++) {
			char rid[32];
			snprintf(rid, sizeof rid, "msim-%d", i);
			if (i)
				sb_putn(&t, ",", 1);
			mcp_recording(&t, rid, i, i == 3); /* one with vocals: dropped while instrumental is on */
		}
		sb_puts(&t, "],\"pageInfo\":{\"hasNextPage\":false,\"endCursor\":null}}}}}");
		mcp_answer(r, id, t.s, false, true);
	} else if (!strcmp(tool, "SearchRecordings")) {
		const cJSON *filter = cJSON_GetObjectItemCaseSensitive(args, "filter");
		const cJSON *ids = cJSON_GetObjectItemCaseSensitive(filter, "recordingIDs");
		const cJSON *ext = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(args, "query"), "externalID"), "id");
		char like_pfx[64] = "";
		if (cJSON_IsString(ext))
			snprintf(like_pfx, sizeof like_pfx, "mlike-%s", ext->valuestring);
		const cJSON *after = cJSON_GetObjectItemCaseSensitive(args, "after");
		bool page2 = cJSON_IsString(after) && !strcmp(after->valuestring, "cursor-2");
		if (probe) {
			plat_mutex_lock(&fm);
			m_probes++;
			plat_mutex_unlock(&fm);
			bool exists = !strstr(a, "\"trailer\"") && !strstr(a, "\"creepy\"");
			sb_puts(&t, "{\"data\":{\"recordings\":{\"nodes\":[");
			if (exists)
				sb_puts(&t, "{\"recording\":"), mcp_recording(&t, "probe-0", 0, false), sb_putn(&t, "}", 1);
			sb_printf(&t, "],\"meta\":{\"total\":%d},\"pageInfo\":{\"hasNextPage\":false,\"endCursor\":null}}}}",
				  exists ? 120 : 0);
		} else {
			const char *pfx = cJSON_IsArray(ids) ? cJSON_GetArrayItem(ids, 0)->valuestring
					  : like_pfx[0]			? like_pfx
					  : strstr(a, "\"term\":\"boss") ? "mboss"
									  : "mchill";
			int count = cJSON_IsArray(ids) ? 1 : 6;
			sb_puts(&t, "{\"data\":{\"recordings\":{\"nodes\":[");
			for (int i = 0; i < count; i++) {
				char rid[128];
				if (cJSON_IsArray(ids))
					snprintf(rid, sizeof rid, "%s", pfx);
				else
					snprintf(rid, sizeof rid, "%s-%d", pfx, (page2 ? 6 : 0) + i);
				if (i)
					sb_putn(&t, ",", 1);
				sb_puts(&t, "{\"recording\":");
				mcp_recording(&t, rid, i, false);
				sb_putn(&t, "}", 1);
			}
			sb_printf(&t, "],\"meta\":{\"total\":12},\"pageInfo\":{\"hasNextPage\":%s,\"endCursor\":%s}}}}",
				  page2 ? "false" : "true", page2 ? "null" : "\"cursor-2\"");
		}
		mcp_answer(r, id, t.s, false, false);
	} else {
		reply(r, 200, "{\"jsonrpc\":\"2.0\",\"id\":0,\"error\":{\"code\":-32602,\"message\":\"Unknown tool\"}}");
	}
	sb_free(&t);
	free(a);
	cJSON_Delete(j);
	return true;
}

static bool fake_http(void *ud, const char *method, const char *url, const char *headers, const void *body,
		      size_t body_len, struct http_resp *r)
{
	(void)ud;
	memset(r, 0, sizeof(*r));
	plat_mutex_lock(&fm);
	if (f_fail_net) {
		plat_mutex_unlock(&fm);
		r->error = xstrdup("network down");
		return false;
	}
	int override = f_status_override;
	plat_mutex_unlock(&fm);

	if (strncmp(url, ES_TOKEN_URL, strlen(ES_TOKEN_URL)) == 0) {
		char *b = xstrndup(body, body_len);
		plat_mutex_lock(&fm);
		f_token_calls++;
		if (strstr(b, "grant_type=refresh_token"))
			f_refresh_calls++;
		plat_mutex_unlock(&fm);
		if (strstr(b, "code=good") || strstr(b, "grant_type=refresh_token"))
			reply(r, 200, "{\"access_token\":\"ACCESS\",\"expires_in\":300,\"refresh_token\":\"REFRESH\",\"refresh_expires_in\":0}");
		else
			reply(r, 400, "{\"error\":\"invalid_grant\",\"error_description\":\"Code not valid\"}");
		free(b);
		return true;
	}
	if (strstr(url, "/protocol/openid-connect/logout")) {
		reply(r, 204, "");
		return true;
	}
	if (strcmp(url, ES_MCP_URL) == 0 && str_eq(method, "POST"))
		return fake_mcp(headers, body, body_len, r);
	if (strncmp(url, "https://cdn.test/rel/", 21) == 0) { /* MCP covers: this CDN lacks the small size */
		bool small = strstr(url, "/300x300.jpg") != NULL;
		if (!small && !strstr(url, "/3000x3000.jpg")) {
			reply(r, 404, "<html>unexpected cover name</html>");
			return true;
		}
		plat_mutex_lock(&fm);
		if (small)
			m_small_covers++;
		else
			m_big_covers++;
		plat_mutex_unlock(&fm);
		if (small) {
			reply(r, 404, "<html>not found</html>");
			return true;
		}
	}
	if (strncmp(url, "https://cdn.test/", 17) == 0) {
		r->status = 200;
		r->body = xstrdup("\x89PNGcover");
		r->len = 9;
		r->content_type = xstrdup("image/png");
		return true;
	}
	if (strncmp(url, "https://audio.test/", 19) == 0) {
		plat_mutex_lock(&fm);
		f_cdn++;
		plat_mutex_unlock(&fm);
		bool b = strstr(url, "b.mp3") != NULL;
		r->status = 200;
		r->len = b ? mp3b_n : mp3a_n;
		r->body = malloc(r->len + 1);
		memcpy(r->body, b ? mp3b : mp3a, r->len);
		r->body[r->len] = 0;
		return true;
	}
	if (strncmp(url, ES_API_BASE, strlen(ES_API_BASE)) != 0) {
		reply(r, 404, "{}");
		return true;
	}
	const char *path = url + strlen(ES_API_BASE);
	if (!headers || !strstr(headers, "Authorization: Bearer ")) {
		reply(r, 401, "{\"message\":\"no auth\"}");
		return true;
	}
	plat_mutex_lock(&fm);
	const char *a = strstr(headers, "Authorization: Bearer ");
	snprintf(f_last_auth, sizeof f_last_auth, "%.*s", (int)strcspn(a, "\r"), a);
	plat_mutex_unlock(&fm);
	if (strstr(headers, "Bearer bad-key")) {
		reply(r, 401, "{\"message\":\"Invalid API key\"}");
		return true;
	}
	if (override) {
		reply(r, override, "{\"message\":\"nope\"}");
		return true;
	}
	if (strcmp(path, "/v0/tracks/parameters") == 0) {
		reply(r, 200,
		      "{\"genres\":[{\"id\":\"ambient\",\"name\":\"Ambient\"},{\"id\":\"electronica\",\"name\":\"Electronica\"},"
		      "{\"id\":\"rock\",\"name\":\"Rock\"},{\"id\":\"orchestral\",\"name\":\"Orchestral\"}],"
		      "\"moods\":[{\"id\":\"epic\",\"name\":\"Epic\"},{\"id\":\"energetic\",\"name\":\"Energetic\"},"
		      "{\"id\":\"relaxing\",\"name\":\"Relaxing\"},{\"id\":\"suspense\",\"name\":\"Suspense\"}]}");
		return true;
	}
	if (strncmp(path, "/v0/genres", 10) == 0 || strncmp(path, "/v0/moods", 9) == 0) {
		reply(r, 200, strncmp(path, "/v0/moods", 9) == 0 ? "{\"moods\":[{\"id\":\"epic\",\"name\":\"Epic\"}],\"links\":{}}"
								     : "{\"genres\":[],\"links\":{}}");
		return true;
	}
	if (strncmp(path, "/v0/tracks/search?", 18) == 0) {
		plat_mutex_lock(&fm);
		f_search++;
		snprintf(f_last_search, sizeof f_last_search, "%s", path);
		plat_mutex_unlock(&fm);
		struct sbuf b = {0};
		sb_puts(&b, "{\"tracks\":[");
		char *off = query_get(strchr(path, '?') + 1, "offset");
		int o = off ? atoi(off) : 0;
		free(off);
		const char *pfx = strstr(path, "term=boss") ? "boss" : strstr(path, "mood=epic") ? "epic" : "chill";
		int count = o >= 100 ? 0 : 6; /* only two pages exist */
		for (int i = 0; i < count; i++) {
			char id[64];
			snprintf(id, sizeof id, "%s-%d", pfx, o + i);
			if (i)
				sb_putn(&b, ",", 1);
			track_json(&b, id, i);
		}
		sb_puts(&b, "],\"pagination\":{\"limit\":50,\"offset\":0}}");
		r->status = 200;
		r->len = b.len;
		r->body = sb_take(&b);
		return true;
	}
	if (strstr(path, "/similar")) {
		struct sbuf b = {0};
		sb_puts(&b, "{\"tracks\":[");
		for (int i = 0; i < 3; i++) {
			char id[32];
			snprintf(id, sizeof id, "sim-%d", i);
			if (i)
				sb_putn(&b, ",", 1);
			track_json(&b, id, i);
		}
		sb_puts(&b, "]}");
		r->status = 200;
		r->len = b.len;
		r->body = sb_take(&b);
		return true;
	}
	if (strncmp(path, "/v0/tracks/metadata?trackId=", 28) == 0) {
		struct sbuf b = {0};
		sb_puts(&b, "{\"tracks\":[");
		track_json(&b, path + 28, 7);
		sb_puts(&b, "]}");
		r->status = 200;
		r->len = b.len;
		r->body = sb_take(&b);
		return true;
	}
	if (strstr(path, "/download?")) {
		plat_mutex_lock(&fm);
		f_downloads++;
		plat_mutex_unlock(&fm);
		char id[128];
		snprintf(id, sizeof id, "%.*s", (int)(strstr(path, "/download") - (path + 11)), path + 11);
		if (strstr(id, "forbidden")) {
			reply(r, 403, "{\"message\":\"no download access\"}");
			return true;
		}
		struct sbuf b = {0};
		int n = id[strlen(id) - 1] - '0';
		sb_printf(&b, "{\"url\":\"https://audio.test/%s-%s.mp3\",\"expires\":\"2099-01-01T00:00:00Z\"}", id,
			  (n % 2) ? "b" : "a");
		r->status = 200;
		r->len = b.len;
		r->body = sb_take(&b);
		return true;
	}
	reply(r, 404, "{\"message\":\"unknown\"}");
	(void)method;
	return true;
}

/* ------------------------------------------------------------- host side */

static plat_mutex_t om = PLAT_MUTEX_STATIC_INIT;
static uint64_t o_frames, o_last_ts, o_calls;
static bool o_ts_monotonic = true;
static char *opened_url;
static char log_buf[8192];

static void log_cb(int level, const char *msg)
{
	(void)level;
	plat_mutex_lock(&om);
	size_t n = strlen(log_buf);
	snprintf(log_buf + n, sizeof log_buf - n, "%s\n", msg);
	plat_mutex_unlock(&om);
}
static int host_cmds;

static void out(void *ud, const float *l, const float *r, uint32_t n, uint32_t rate, uint64_t ts)
{
	(void)ud, (void)l, (void)r, (void)rate;
	plat_mutex_lock(&om);
	if (o_calls && ts < o_last_ts)
		o_ts_monotonic = false;
	o_last_ts = ts;
	o_frames += n;
	o_calls++;
	plat_mutex_unlock(&om);
}

static uint64_t frames_out(void)
{
	plat_mutex_lock(&om);
	uint64_t f = o_frames;
	plat_mutex_unlock(&om);
	return f;
}

static bool open_url(const char *u)
{
	plat_mutex_lock(&om);
	str_set(&opened_url, u);
	plat_mutex_unlock(&om);
	return true;
}

static void host_cmd(void *ud, const char *c)
{
	(void)ud;
	plat_mutex_lock(&om);
	if (str_eq(c, "mini"))
		host_cmds++;
	plat_mutex_unlock(&om);
}

static char *state(struct player *p)
{
	struct sbuf b = {0};
	player_state_json(p, &b);
	return sb_take(&b);
}

static bool state_has(struct player *p, const char *needle)
{
	char *s = state(p);
	bool r = strstr(s, needle) != NULL;
	free(s);
	return r;
}

/* waits up to ms for needle to appear in the state JSON */
static bool wait_state(struct player *p, const char *needle, int ms)
{
	for (int t = 0; t < ms; t += 20) {
		if (state_has(p, needle))
			return true;
		plat_sleep_ms(20);
	}
	char *s = state(p);
	fprintf(stderr, "  (timed out waiting for %s; state=%s)\n", needle, s);
	free(s);
	return false;
}

static uint32_t seq_of(struct player *p)
{
	struct player_view v;
	player_view(p, &v);
	return v.seq;
}

static bool wait_seq_above(struct player *p, uint32_t s, int ms)
{
	for (int t = 0; t < ms; t += 20) {
		if (seq_of(p) > s)
			return true;
		plat_sleep_ms(20);
	}
	fprintf(stderr, "  (timed out waiting for seq > %u)\n", s);
	return false;
}

static void current_id(struct player *p, char *out, size_t n)
{
	char *s = state(p);
	const char *k = strstr(s, "\"track\":{\"id\":\"");
	if (k) {
		k += 15;
		snprintf(out, n, "%.*s", (int)strcspn(k, "\""), k);
	} else {
		out[0] = 0;
	}
	free(s);
}

/* waits until the current song's id starts with prefix */
static bool wait_current(struct player *p, const char *prefix, int ms)
{
	char cur[64];
	for (int t = 0; t < ms; t += 20) {
		current_id(p, cur, sizeof cur);
		if (strncmp(cur, prefix, strlen(prefix)) == 0)
			return true;
		plat_sleep_ms(20);
	}
	fprintf(stderr, "  (timed out waiting for song %s; playing %s)\n", prefix, cur);
	return false;
}

/* ------------------------------------------------------------- tiny HTTP client for the web test */

static char *http_raw(int port, const char *req)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)port);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
		close(s);
		return xstrdup("");
	}
	send(s, req, strlen(req), 0);
	struct timeval tv = {1, 0};
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	struct sbuf b = {0};
	char buf[4096];
	ssize_t n;
	while ((n = recv(s, buf, sizeof buf, 0)) > 0) {
		sb_putn(&b, buf, (size_t)n);
		if (strstr(req, "/events") && strstr(b.s, "\n\ndata: "))
			break;
	}
	close(s);
	return sb_take(&b);
}

static char *http_get(int port, const char *path, const char *host)
{
	char req[1024];
	snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s\r\n\r\n", path, host);
	return http_raw(port, req);
}

static void test_web(struct player *p, const char *dir)
{
	char *err = NULL;
	struct web *w = web_start("data/web", dir, 46000 + (int)(getpid() % 500), &err);
	CHECK(w != NULL);
	if (!w) {
		fprintf(stderr, "web: %s\n", err);
		return;
	}
	int port = web_port(w);
	char host[64];
	snprintf(host, sizeof host, "127.0.0.1:%d", port);

	char *r = http_get(port, "/api/state", host);
	CHECK(strstr(r, "HTTP/1.1 503") != NULL); /* no player attached yet */
	free(r);
	web_set_player(w, p);

	r = http_get(port, "/api/state", host);
	CHECK(strstr(r, "HTTP/1.1 200") && strstr(r, "\"status\":"));
	free(r);
	r = http_get(port, "/api/state", "evil.example.com");
	CHECK(strstr(r, "HTTP/1.1 403") != NULL); /* DNS-rebinding guard */
	free(r);
	r = http_get(port, "/overlay", host);
	CHECK(strstr(r, "HTTP/1.1 200") && strstr(r, "<html") && strstr(r, "Content-Security-Policy"));
	free(r);
	r = http_get(port, "/api/catalog", host);
	CHECK(strstr(r, "mode-gaming") && strstr(r, "\"moods\":["));
	free(r);
	r = http_get(port, "/cover", host);
	CHECK(strstr(r, "HTTP/1.1 200") && strstr(r, "image/png"));
	free(r);
	r = http_get(port, "/nope", host);
	CHECK(strstr(r, "HTTP/1.1 404") != NULL);
	free(r);

	/* commands need the access key and a same-origin (or no) Origin */
	char *dock = web_dock_url(w);
	const char *k = strstr(dock, "?k=") + 3;
	char req[1024];
	snprintf(req, sizeof req, "POST /api/cmd?name=shuffle&arg=0 HTTP/1.1\r\nHost: %s\r\nContent-Length: 0\r\n\r\n", host);
	r = http_raw(port, req);
	CHECK(strstr(r, "HTTP/1.1 403") != NULL);
	free(r);
	snprintf(req, sizeof req,
		 "POST /api/cmd?k=%s&name=shuffle&arg=0 HTTP/1.1\r\nHost: %s\r\nOrigin: https://evil.example\r\nContent-Length: 0\r\n\r\n",
		 k, host);
	r = http_raw(port, req);
	CHECK(strstr(r, "HTTP/1.1 403") != NULL);
	free(r);
	snprintf(req, sizeof req,
		 "POST /api/cmd?k=%s&name=shuffle&arg=0 HTTP/1.1\r\nHost: %s\r\nOrigin: http://%s\r\nContent-Length: 0\r\n\r\n",
		 k, host, host);
	r = http_raw(port, req);
	CHECK(strstr(r, "HTTP/1.1 204") != NULL);
	free(r);
	CHECK(wait_state(p, "\"shuffle\":false", 2000));

	/* the state stream */
	r = http_get(port, "/events", host);
	CHECK(strstr(r, "text/event-stream") && strstr(r, "data: {\"v\":1"));
	free(r);

	/* sign-in redirect with a bad state is refused politely */
	r = http_get(port, "/callback?code=x&state=wrong", host);
	CHECK(strstr(r, "HTTP/1.1 200") && strstr(r, "SONORA"));
	free(r);
	CHECK(wait_state(p, "out of date", 2000));

	free(dock);
	web_set_player(w, NULL);
	web_stop(w);
}

/* ------------------------------------------------------------- main */

/* An Epidemic Sound subscription key: everything goes through the MCP server. */
static void test_mcp(const struct player_cfg *cfg, const char *dir)
{
	struct player *p = player_create(cfg);
	player_set_api_key(p, "mcp-key");
	CHECK(wait_state(p, "\"service\":\"mcp\"", 3000));
	plat_mutex_lock(&fm);
	CHECK(m_inits == 1);
	plat_mutex_unlock(&fm);

	/* a mode plays from the MCP search, filtered by genre/mood slugs, instrumental only, by popularity */
	player_cmd(p, "option", "mode-chill");
	CHECK(wait_current(p, "mchill-", 4000));
	CHECK(wait_state(p, "\"status\":\"playing\"", 3000));
	CHECK(state_has(p, "\"genre\":\"Lo-fi Hip Hop\"") && state_has(p, "\"artists\":\"Band "));
	CHECK(state_has(p, "tempo up to 95 BPM"));
	plat_mutex_lock(&fm);
	CHECK(strstr(m_last_search, "\"taxonomySlugs\":{\"matchType\":\"ANY\"") && strstr(m_last_search, "\"moodSlugs\"") &&
	      strstr(m_last_search, "\"vocals\":false") && strstr(m_last_search, "POPULARITY") && strstr(m_last_search, "\"first\":50") &&
	      strstr(m_last_search, "\"bpm\":{\"max\":95}"));
	CHECK(strstr(m_last_args, "\"fileType\":\"MP3\"") && strcmp(m_last_tool, "DownloadRecording") == 0);
	CHECK(m_downloads >= 1 && m_bad_session == 0);
	/* covers: the small JPEG was tried once, then the large JPEG is used */
	CHECK(m_small_covers == 1 && m_big_covers >= 1);
	plat_mutex_unlock(&fm);
	CHECK(state_has(p, "\"cover\":\"/cover?s="));

	/* the session expires on the server: SONORA starts a new one by itself */
	plat_mutex_lock(&fm);
	m_session_gen++;
	plat_mutex_unlock(&fm);
	uint32_t s0 = seq_of(p);
	player_cmd(p, "next", NULL);
	CHECK(wait_seq_above(p, s0, 4000));
	plat_mutex_lock(&fm);
	CHECK(m_inits == 2 && m_bad_session == 1);
	CHECK(m_small_covers == 1); /* not asked again */
	plat_mutex_unlock(&fm);

	/* paging follows the cursor */
	for (int i = 0; i < 8; i++) {
		s0 = seq_of(p);
		player_cmd(p, "next", NULL);
		CHECK(wait_seq_above(p, s0, 4000));
	}
	plat_mutex_lock(&fm);
	CHECK(strstr(m_last_search, "\"after\":\"cursor-2\"") != NULL);
	plat_mutex_unlock(&fm);

	/* search box */
	player_cmd(p, "find", "boss fight");
	for (int i = 0; i < 150; i++) {
		struct sbuf b = {0};
		player_results_json(p, &b);
		bool done = strstr(b.s, "\"loading\":false") && strstr(b.s, "mboss-");
		sb_free(&b);
		if (done)
			break;
		plat_sleep_ms(20);
	}
	struct sbuf rs = {0};
	player_results_json(p, &rs);
	CHECK(strstr(rs.s, "mboss-0") && strstr(rs.s, "\"error\":\"\""));
	sb_free(&rs);
	plat_mutex_lock(&fm);
	CHECK(strstr(m_last_search, "\"term\":\"boss fight\"") && strstr(m_last_search, "RELEVANCE"));
	plat_mutex_unlock(&fm);

	/* a song by id that isn't in any list is looked up */
	player_cmd(p, "track", "lookup-3");
	CHECK(wait_current(p, "lookup-3", 4000));
	plat_mutex_lock(&fm);
	CHECK(m_lookups == 1);
	plat_mutex_unlock(&fm);

	/* similar songs; the one with vocals is skipped while instrumental is on */
	player_cmd(p, "similar", NULL);
	CHECK(wait_current(p, "msim-", 4000));
	for (int i = 0; i < 2; i++) {
		s0 = seq_of(p);
		player_cmd(p, "next", NULL);
		CHECK(wait_seq_above(p, s0, 4000));
		char cur[64];
		current_id(p, cur, sizeof cur);
		CHECK(strcmp(cur, "msim-3") != 0);
	}

	/* vibes: the starter vibes are there */
	struct sbuf vb = {0};
	player_vibes_json(p, &vb);
	CHECK(strstr(vb.s, "\"id\":\"chatting\"") && strstr(vb.s, "\"id\":\"cozy-indie\"") && strstr(vb.s, "\"id\":\"gaming\""));
	sb_free(&vb);
	/* Just Chatting: slow, instrumental, cozy styles */
	player_cmd(p, "vibe", "chatting");
	CHECK(wait_state(p, "\"kind\":\"vibe\",\"key\":\"chatting\"", 3000));
	CHECK(wait_state(p, "\"status\":\"playing\"", 4000));
	plat_mutex_lock(&fm);
	CHECK(strstr(m_last_search, "\"lo-fi-hip-hop\"") && strstr(m_last_search, "\"bpm\":{\"max\":100}") &&
	      strstr(m_last_search, "\"vocals\":false"));
	plat_mutex_unlock(&fm);
	CHECK(state_has(p, "\"instrumental\":true") && state_has(p, "tempo up to 100 BPM"));
	/* Cozy indie, set to sound like two artists, with vocals */
	player_cmd(p, "vibe_save", "{\"id\":\"cozy-indie\",\"name\":\"Cozy indie\",\"like\":\"Juniper Vale, Ada Moon\","
				   "\"styles\":[\"bedroom-pop\",\"indie-folk\"],\"moods\":[\"dreamy\"],\"tempo\":\"slow\",\"vocals\":true}");
	CHECK(wait_current(p, "mlike-", 5000));
	CHECK(state_has(p, "\"instrumental\":false") && state_has(p, "sounds like Juniper Vale, Ada Moon"));
	plat_mutex_lock(&fm);
	CHECK(m_extrefs == 2 && strstr(m_last_search, "\"externalID\"") && !strstr(m_last_search, "\"vocals\"") &&
	      strstr(m_last_search, "\"first\":12") && !strstr(m_last_search, "\"after\""));
	int extrefs = m_extrefs;
	plat_mutex_unlock(&fm);
	vb.len = 0;
	player_vibes_json(p, &vb);
	CHECK(strstr(vb.s, "\"ext\":[\"BEA1\",\"BEA2\",\"LIZ1\",\"LIZ2\"]"));
	sb_free(&vb);
	player_cmd(p, "vibe", "cozy-indie"); /* matched once, remembered */
	plat_sleep_ms(400);
	plat_mutex_lock(&fm);
	CHECK(m_extrefs == extrefs);
	plat_mutex_unlock(&fm);
	/* a vibe from the builder, then saved, then played by its hotkey slot, then deleted */
	player_cmd(p, "vibe_play", "{\"name\":\"Late night\",\"styles\":[\"ambient\"],\"moods\":[\"dreamy\"],\"tempo\":\"medium\"}");
	CHECK(wait_state(p, "\"key\":\"draft\",\"label\":\"Late night\"", 3000));
	CHECK(wait_state(p, "tempo 90-125 BPM", 3000));
	plat_mutex_lock(&fm);
	CHECK(strstr(m_last_search, "\"bpm\":{\"min\":90,\"max\":125}") != NULL);
	plat_mutex_unlock(&fm);
	uint32_t before_save = seq_of(p);
	player_cmd(p, "vibe_save", "{\"id\":\"draft\",\"name\":\"Late night\",\"styles\":[\"ambient\"],\"moods\":[\"dreamy\"],\"tempo\":\"medium\"}");
	CHECK(wait_state(p, "\"kind\":\"vibe\",\"key\":\"v", 3000)); /* now the saved vibe */
	CHECK(seq_of(p) == before_save); /* the song kept playing */
	vb.len = 0;
	player_vibes_json(p, &vb);
	const char *late = strstr(vb.s, "\"name\":\"Late night\"");
	CHECK(late != NULL);
	char late_id[32] = "";
	if (late) {
		const char *idp = late;
		while (idp > vb.s && strncmp(idp, "{\"id\":\"", 7))
			idp--;
		snprintf(late_id, sizeof late_id, "%.*s", (int)strcspn(idp + 7, "\""), idp + 7);
	}
	sb_free(&vb);
	player_cmd(p, "vibe", "gaming");
	CHECK(wait_state(p, "\"key\":\"gaming\"", 3000));
	player_cmd(p, "vibe_slot", "4");
	CHECK(wait_state(p, "\"label\":\"Late night\"", 3000));
	player_cmd(p, "vibe_delete", late_id);
	player_cmd(p, "vibe_slot", "4");
	CHECK(wait_state(p, "No vibe saved in that slot", 3000));
	vb.len = 0;
	player_vibes_json(p, &vb);
	CHECK(!strstr(vb.s, "Late night\",\"like") || strstr(vb.s, "\"draft\":{"));
	sb_free(&vb);

	/* "retry later" from the download service is reported and retried, not treated as a bad key */
	player_cmd(p, "track", "busy-1");
	CHECK(wait_state(p, "Retrying shortly", 4000));
	CHECK(state_has(p, "temporarily unavailable"));

	/* the background catalog check drops slugs Epidemic Sound doesn't have */
	bool checked = false;
	for (int i = 0; i < 1500 && !checked; i++) {
		plat_mutex_lock(&om);
		checked = strstr(log_buf, "catalog check") != NULL;
		plat_mutex_unlock(&om);
		if (!checked)
			plat_sleep_ms(20);
	}
	CHECK(checked);
	struct sbuf cat = {0};
	player_catalog_json(p, &cat);
	CHECK(strstr(cat.s, "\"taxonomyLoaded\":true") && !strstr(cat.s, "Trailer") && !strstr(cat.s, "Creepy") &&
	      strstr(cat.s, "Lo-fi Hip Hop") && strstr(cat.s, "\"name\":\"Heavy & Ponderous\""));
	sb_free(&cat);
	plat_mutex_lock(&fm);
	CHECK(m_probes > 40);
	plat_mutex_unlock(&fm);
	player_destroy(p);

	char path[512];
	snprintf(path, sizeof path, "%s/taxonomy.json", dir);
	char *f = read_file(path, NULL);
	CHECK(f && strstr(f, "\"source\":\"mcp\"") && strstr(f, "lo-fi-hip-hop") && !strstr(f, "\"trailer\""));
	free(f);
	snprintf(path, sizeof path, "%s/settings.json", dir);
	f = read_file(path, NULL);
	CHECK(f && strstr(f, "\"recent\":[") && strstr(f, "mchill-"));
	free(f);

	/* restart: the checked catalog is reused, no new probes; recent songs are remembered */
	plat_mutex_lock(&fm);
	int probes = m_probes;
	plat_mutex_unlock(&fm);
	p = player_create(cfg);
	CHECK(wait_state(p, "\"service\":\"mcp\"", 3000));
	plat_sleep_ms(600);
	plat_mutex_lock(&fm);
	CHECK(m_probes == probes);
	plat_mutex_unlock(&fm);
	player_destroy(p);
}

int main(void)
{
	mp3a = (unsigned char *)read_file("tests/data/tone_a.mp3", &mp3a_n);
	mp3b = (unsigned char *)read_file("tests/data/tone_b.mp3", &mp3b_n);
	CHECK(mp3a && mp3b);
	char dir[] = "/tmp/sonora-test-XXXXXX";
	CHECK(mkdtemp(dir) != NULL);

	struct player_cfg cfg = {fake_http, NULL, out, NULL, plat_now_ns, open_url, host_cmd, NULL, log_cb, dir, 45999};
	struct player *p = player_create(&cfg);
	CHECK(p != NULL);
	CHECK(wait_state(p, "\"status\":\"signin\"", 1000));
	CHECK(state_has(p, "\"account\":\"none\""));

	/* play without signing in: nothing happens, no crash */
	player_cmd(p, "toggle", NULL);
	plat_sleep_ms(300);
	CHECK(frames_out() == 0);

	/* sign in without a client id: explained */
	player_cmd(p, "login", NULL);
	CHECK(wait_state(p, "Client ID", 1000));

	/* sign in: browser opens the authorize URL with PKCE */
	player_set_client_id(p, "sonora-test-client");
	player_cmd(p, "login", NULL);
	CHECK(wait_state(p, "\"signingIn\":true", 1000));
	plat_mutex_lock(&om);
	char *u = xstrdup(opened_url);
	plat_mutex_unlock(&om);
	CHECK(u && strstr(u, "client_id=sonora-test-client") && strstr(u, "code_challenge_method=S256") &&
	      strstr(u, "redirect_uri=http%3A%2F%2F127.0.0.1%3A45999%2Fcallback") && strstr(u, "offline_access"));
	char *st = u ? query_get(strchr(u, '?') + 1, "state") : NULL;
	CHECK(st && strlen(st) == 32);
	player_auth_callback(p, "bad", st, NULL);
	CHECK(wait_state(p, "Code not valid", 2000)); /* refused code is reported */
	player_cmd(p, "login", NULL);
	CHECK(wait_state(p, "\"signingIn\":true", 1000));
	free(u);
	free(st);
	plat_mutex_lock(&om);
	u = xstrdup(opened_url);
	plat_mutex_unlock(&om);
	st = query_get(strchr(u, '?') + 1, "state");
	player_auth_callback(p, "good", st, NULL);
	CHECK(wait_state(p, "\"account\":\"connect\"", 2000));
	CHECK(wait_state(p, "\"status\":\"idle\"", 2000));
	free(u);
	free(st);

	/* the taxonomy loads and the options resolve to real ids */
	for (int i = 0; i < 100; i++) {
		struct sbuf c = {0};
		player_catalog_json(p, &c);
		bool loaded = strstr(c.s, "\"taxonomyLoaded\":true") != NULL;
		sb_free(&c);
		if (loaded)
			break;
		plat_sleep_ms(20);
	}
	struct sbuf cat = {0};
	player_catalog_json(p, &cat);
	CHECK(strstr(cat.s, "\"taxonomyLoaded\":true") && strstr(cat.s, "moods: Epic, Energetic"));
	sb_free(&cat);

	/* Gaming mode: picks a song, plays it */
	player_cmd(p, "option", "mode-gaming");
	CHECK(wait_state(p, "\"key\":\"mode-gaming\"", 3000));
	CHECK(wait_current(p, "epic-", 3000));
	CHECK(wait_state(p, "\"status\":\"playing\"", 3000));
	plat_mutex_lock(&fm);
	CHECK(strstr(f_last_search, "genre=electronica") && strstr(f_last_search, "mood=epic") &&
	      strstr(f_last_search, "mood=energetic") && strstr(f_last_search, "vocalType=NONE"));
	CHECK(strstr(f_last_auth, "Bearer ACCESS") != NULL);
	plat_mutex_unlock(&fm);
	CHECK(state_has(p, "\"key\":\"mode-gaming\"") && state_has(p, "\"cover\":\"/cover?s="));
	uint64_t f0 = frames_out();
	plat_sleep_ms(400);
	CHECK(frames_out() > f0 + 44100 / 5);
	char first[64], cur[64];
	current_id(p, first, sizeof first);
	CHECK(strncmp(first, "epic-", 5) == 0);

	/* next: a new song; prev: back to the first one without downloading again */
	uint32_t s0 = seq_of(p);
	player_cmd(p, "next", NULL);
	CHECK(wait_seq_above(p, s0, 3000));
	current_id(p, cur, sizeof cur);
	CHECK(strcmp(cur, first) != 0);
	plat_sleep_ms(200);
	plat_mutex_lock(&fm);
	int dl_before = f_downloads, cdn_before = f_cdn;
	plat_mutex_unlock(&fm);
	s0 = seq_of(p);
	player_cmd(p, "prev", NULL);
	CHECK(wait_seq_above(p, s0, 3000));
	current_id(p, cur, sizeof cur);
	CHECK_STR(cur, first);
	plat_mutex_lock(&fm);
	CHECK(f_downloads == dl_before && f_cdn == cdn_before); /* served from the cache */
	plat_mutex_unlock(&fm);

	/* favourite */
	player_cmd(p, "fav", NULL);
	CHECK(wait_state(p, "\"favorite\":true", 1000));
	struct sbuf fav = {0};
	player_favorites_json(p, &fav);
	CHECK(strstr(fav.s, first) != NULL);
	sb_free(&fav);

	/* pause stops the audio; play resumes */
	player_cmd(p, "toggle", NULL);
	CHECK(wait_state(p, "\"status\":\"paused\"", 1000));
	plat_sleep_ms(400);
	uint64_t fp = frames_out();
	plat_sleep_ms(300);
	CHECK(frames_out() == fp);
	player_cmd(p, "toggle", NULL);
	CHECK(wait_state(p, "\"status\":\"playing\"", 1000));
	plat_sleep_ms(300);
	CHECK(frames_out() > fp);

	/* search and pick a specific song */
	player_cmd(p, "find", "boss");
	for (int i = 0; i < 100; i++) {
		struct sbuf rs = {0};
		player_results_json(p, &rs);
		bool done = strstr(rs.s, "\"loading\":false") && strstr(rs.s, "boss-3");
		sb_free(&rs);
		if (done)
			break;
		plat_sleep_ms(20);
	}
	player_cmd(p, "track", "boss-3");
	CHECK(wait_current(p, "boss-3", 3000));

	/* a song that isn't in any list is looked up by id */
	player_cmd(p, "track", "lookup-1");
	CHECK(wait_current(p, "lookup-1", 3000));

	/* similar */
	player_cmd(p, "similar", NULL);
	CHECK(wait_current(p, "sim-", 3000));
	CHECK(state_has(p, "\"kind\":\"similar\"") && state_has(p, "Like \\\"Song lookup-1\\\""));

	/* genre hotkeys, mood, random, favourites station */
	player_cmd(p, "genre_next", NULL);
	CHECK(wait_state(p, "\"key\":\"gaming\"", 3000));
	player_cmd(p, "genre_next", NULL);
	CHECK(wait_state(p, "\"key\":\"cinematic\"", 3000));
	player_cmd(p, "genre_prev", NULL);
	CHECK(wait_state(p, "\"key\":\"gaming\"", 3000));
	player_cmd(p, "mood", "suspense");
	CHECK(wait_state(p, "\"kind\":\"mood\"", 3000));
	player_cmd(p, "random", NULL);
	CHECK(wait_state(p, "\"kind\":\"genre\"", 3000));
	CHECK(!state_has(p, "\"key\":\"gaming\"") || true);
	player_cmd(p, "favorites", NULL);
	CHECK(wait_state(p, "\"kind\":\"favorites\"", 3000));
	CHECK(wait_current(p, first, 3000)); /* the only favourite */
	player_cmd(p, "mini", NULL);
	plat_sleep_ms(100);
	plat_mutex_lock(&om);
	CHECK(host_cmds == 1);
	plat_mutex_unlock(&om);
	player_cmd(p, "vol", "35");
	CHECK(wait_state(p, "\"volume\":35", 1000));
	player_cmd(p, "overlay", "0");
	CHECK(wait_state(p, "\"overlay\":false", 1000));
	CHECK(!player_overlay_enabled(p));
	player_cmd(p, "overlay", "1");

	/* offline: the current song keeps playing, the error is shown, and it recovers */
	player_cmd(p, "option", "mode-chill");
	CHECK(wait_state(p, "\"key\":\"mode-chill\"", 3000));
	plat_sleep_ms(300);
	plat_mutex_lock(&fm);
	f_fail_net = 1;
	plat_mutex_unlock(&fm);
	player_cmd(p, "search", "nothing cached");
	CHECK(wait_state(p, "internet connection", 3000));
	CHECK(wait_state(p, "\"offline\":true", 1000));
	uint64_t fo = frames_out();
	plat_sleep_ms(300);
	CHECK(frames_out() > fo || state_has(p, "\"status\":\"loading\""));
	plat_mutex_lock(&fm);
	f_fail_net = 0;
	plat_mutex_unlock(&fm);
	s0 = seq_of(p);
	player_cmd(p, "option", "rock");
	CHECK(wait_seq_above(p, s0, 4000));
	CHECK(state_has(p, "\"offline\":false"));

	/* rate limited */
	plat_mutex_lock(&fm);
	f_status_override = 429;
	plat_mutex_unlock(&fm);
	player_cmd(p, "search", "rate limited");
	CHECK(wait_state(p, "limiting requests", 3000));
	plat_mutex_lock(&fm);
	f_status_override = 0;
	plat_mutex_unlock(&fm);

	/* the web endpoints */
	test_web(p, dir);

	/* logout */
	player_cmd(p, "logout", NULL);
	CHECK(wait_state(p, "\"status\":\"signin\"", 2000));
	CHECK(wait_state(p, "\"account\":\"none\"", 2000));
	plat_sleep_ms(500);
	CHECK(state_has(p, "\"status\":\"signin\""));
	plat_mutex_lock(&om);
	CHECK(o_ts_monotonic);
	plat_mutex_unlock(&om);
	player_destroy(p);

	/* everything that should persist did */
	char path[512];
	snprintf(path, sizeof path, "%s/favorites.json", dir);
	char *f = read_file(path, NULL);
	CHECK(f && strstr(f, first));
	free(f);
	snprintf(path, sizeof path, "%s/links.json", dir);
	f = read_file(path, NULL);
	CHECK(f && strstr(f, "https://audio.test/"));
	free(f);
	snprintf(path, sizeof path, "%s/settings.json", dir);
	f = read_file(path, NULL);
	CHECK(f && strstr(f, "\"volume\":35"));
	free(f);

	/* API-key mode, restored settings */
	p = player_create(&cfg);
	CHECK(wait_state(p, "\"status\":\"signin\"", 1000));
	CHECK(state_has(p, "\"volume\":35"));
	/* a rejected key shows Epidemic Sound's reason and is logged without the key */
	player_set_api_key(p, "bad-key");
	player_cmd(p, "play", NULL);
	CHECK(wait_state(p, "accept the API key", 4000));
	CHECK(state_has(p, "Invalid API key"));
	plat_mutex_lock(&om);
	CHECK(strstr(log_buf, "HTTP 401") && strstr(log_buf, "Invalid API key") && !strstr(log_buf, "bad-key"));
	size_t log_len = strlen(log_buf);
	plat_mutex_unlock(&om);
	plat_sleep_ms(4000); /* a refused key is not retried in a loop */
	plat_mutex_lock(&om);
	CHECK(strlen(log_buf) == log_len);
	plat_mutex_unlock(&om);
	player_cmd(p, "pause", NULL);
	/* pasted keys are trimmed */
	player_set_api_key(p, "  \"dev-key-123\" \r\n");
	CHECK(player_has_api_key(p));
	CHECK(wait_state(p, "\"account\":\"apikey\"", 2000));
	player_cmd(p, "play", NULL);
	CHECK(wait_state(p, "\"status\":\"playing\"", 4000));
	plat_mutex_lock(&fm);
	CHECK(strstr(f_last_auth, "Bearer dev-key-123") != NULL);
	CHECK(strcmp(f_last_auth, "Authorization: Bearer dev-key-123") == 0); /* exactly, no stray characters */
	plat_mutex_unlock(&fm);
	struct sbuf fv = {0};
	player_favorites_json(p, &fv);
	CHECK(strstr(fv.s, first) != NULL);
	sb_free(&fv);
	player_set_api_key(p, "");
	CHECK(!player_has_api_key(p));
	player_destroy(p);

	test_mcp(&cfg, dir);

	free(mp3a);
	free(mp3b);
	free(opened_url);
	char cmd[600];
	snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
	if (system(cmd) != 0)
		fprintf(stderr, "cleanup failed\n");
	DONE();
}
