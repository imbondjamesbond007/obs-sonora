/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "mcp.h"
#include "version.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ transport */

void mcp_init(struct mcp *c, http_fn http, void *http_ud, const char *url, void (*log)(int, const char *))
{
	memset(c, 0, sizeof(*c));
	plat_mutex_init(&c->m);
	c->http = http;
	c->http_ud = http_ud;
	c->url = xstrdup(url ? url : ES_MCP_URL);
	c->log = log;
}

void mcp_free(struct mcp *c)
{
	free(c->url);
	free(c->session);
	free(c->proto);
	plat_mutex_destroy(&c->m);
	memset(c, 0, sizeof(*c));
}

void mcp_reset(struct mcp *c)
{
	plat_mutex_lock(&c->m);
	free(c->session);
	free(c->proto);
	c->session = c->proto = NULL;
	c->ready = false;
	c->gen++;
	plat_mutex_unlock(&c->m);
}

static void logf_(struct mcp *c, int level, const char *fmt, const char *a, int n, const char *b)
{
	if (!c->log)
		return;
	char line[600];
	snprintf(line, sizeof line, fmt, a ? a : "", n, b ? b : "");
	for (char *s = line; *s; s++)
		if (*s == '\r' || *s == '\n')
			*s = ' ';
	c->log(level, line);
}

/* Epidemic Sound's explanation in an HTTP error body, if any. */
static char *body_detail(const struct http_resp *r)
{
	if (!r->body || !*r->body)
		return NULL;
	char *out = NULL;
	cJSON *j = cJSON_Parse(r->body);
	if (j) {
		const cJSON *e = cJSON_GetObjectItemCaseSensitive(j, "error");
		if (cJSON_IsObject(e)) {
			const cJSON *m = cJSON_GetObjectItemCaseSensitive(e, "message");
			if (cJSON_IsString(m))
				out = xstrdup(m->valuestring);
		}
		static const char *keys[] = {"message", "error_description", "detail", "error", "title"};
		for (size_t i = 0; i < 5 && !out; i++) {
			const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, keys[i]);
			if (cJSON_IsString(v) && v->valuestring[0])
				out = xstrdup(v->valuestring);
		}
		cJSON_Delete(j);
	} else if (r->len < 200 && !strchr(r->body, '<')) {
		out = xstrdup(r->body);
	}
	if (out && strlen(out) > 200)
		strcpy(out + 197, "...");
	return out;
}

static int post(struct mcp *c, const char *auth, const char *session, const char *proto, const char *body,
		struct http_resp *r, char **err)
{
	struct sbuf h = {0};
	sb_puts(&h, auth ? auth : "");
	sb_puts(&h, "Content-Type: application/json\r\nAccept: application/json, text/event-stream\r\n");
	if (session && *session)
		sb_printf(&h, "Mcp-Session-Id: %s\r\n", session);
	if (proto && *proto)
		sb_printf(&h, "MCP-Protocol-Version: %s\r\n", proto);
	memset(r, 0, sizeof(*r));
	bool ok = c->http(c->http_ud, "POST", c->url, h.s, body, strlen(body), r);
	memset(h.s, 0, h.len); /* holds the key */
	sb_free(&h);
	if (!ok) {
		if (err && !*err)
			*err = xstrdup(r->error ? r->error : "Can't reach Epidemic Sound. Check your internet connection.");
		return 0;
	}
	return r->status;
}

int mcp_connect(struct mcp *c, const char *auth, char **err)
{
	plat_mutex_lock(&c->m);
	if (c->ready) {
		plat_mutex_unlock(&c->m);
		return 200;
	}
	uint32_t gen = c->gen;
	int id = ++c->next_id;
	plat_mutex_unlock(&c->m);

	struct sbuf b = {0};
	sb_printf(&b,
		  "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"%s\","
		  "\"capabilities\":{},\"clientInfo\":{\"name\":\"SONORA for OBS\",\"version\":\"%s\"}}}",
		  id, MCP_PROTOCOL, SONORA_VERSION);
	struct http_resp r;
	int st = post(c, auth, NULL, NULL, b.s, &r, err);
	sb_free(&b);
	if (st != 200) {
		if (st > 0) {
			if (err && !*err)
				*err = body_detail(&r);
			logf_(c, st == 401 || st == 403 ? 2 : 1, "[SONORA] MCP initialize -> HTTP %s%d: %.300s", "", st,
			      r.body ? r.body : "");
		}
		http_resp_free(&r);
		return st;
	}
	cJSON *msg = mcp_extract(r.body, r.len, r.content_type, id);
	char sid[256] = "";
	http_resp_header(&r, "Mcp-Session-Id", sid, sizeof sid);
	http_resp_free(&r);
	if (!msg) {
		if (err && !*err)
			*err = xstrdup("Epidemic Sound's MCP server sent an unexpected answer.");
		return 502;
	}
	const cJSON *e = cJSON_GetObjectItemCaseSensitive(msg, "error");
	if (e) {
		const cJSON *m = cJSON_GetObjectItemCaseSensitive(e, "message");
		if (err && !*err)
			*err = xstrdup(cJSON_IsString(m) ? m->valuestring : "The MCP server refused to start a session.");
		logf_(c, 2, "[SONORA] MCP initialize refused: %s%.0d%s", cJSON_IsString(m) ? m->valuestring : "", 0, "");
		cJSON_Delete(msg);
		return 400;
	}
	const cJSON *pv = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(msg, "result"), "protocolVersion");
	char *proto = xstrdup(cJSON_IsString(pv) ? pv->valuestring : MCP_PROTOCOL);
	cJSON_Delete(msg);

	plat_mutex_lock(&c->m);
	bool keep = gen == c->gen;
	if (keep) {
		free(c->session);
		free(c->proto);
		c->session = sid[0] ? xstrdup(sid) : NULL;
		c->proto = proto;
		proto = NULL;
		c->ready = true;
	}
	char *s_copy = xstrdup(c->session), *p_copy = xstrdup(c->proto);
	plat_mutex_unlock(&c->m);
	free(proto);
	if (keep) {
		/* tell the server we're ready; the answer (202) doesn't matter */
		struct http_resp n;
		post(c, auth, s_copy, p_copy, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", &n, NULL);
		http_resp_free(&n);
		logf_(c, 0, "[SONORA] Connected to Epidemic Sound's MCP server (protocol %s)%.0d%s", p_copy, 0, "");
	}
	free(s_copy);
	free(p_copy);
	return 200;
}

int mcp_call(struct mcp *c, const char *auth, const char *tool, const char *args_json, char **result, char **err,
	     int *retry_after)
{
	*result = NULL;
	if (retry_after)
		*retry_after = 0;
	for (int attempt = 0; attempt < 2; attempt++) {
		int st = mcp_connect(c, auth, err);
		if (st != 200)
			return st;
		plat_mutex_lock(&c->m);
		char *session = xstrdup(c->session), *proto = xstrdup(c->proto);
		int id = ++c->next_id;
		plat_mutex_unlock(&c->m);
		struct sbuf b = {0};
		sb_printf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/call\",\"params\":{\"name\":", id);
		sb_json_str(&b, tool);
		sb_puts(&b, ",\"arguments\":");
		sb_puts(&b, args_json && *args_json ? args_json : "{}");
		sb_puts(&b, "}}");
		struct http_resp r;
		st = post(c, auth, session, proto, b.s, &r, err);
		sb_free(&b);
		bool had_session = session != NULL;
		free(session);
		free(proto);
		/* the session expired or the server restarted: start a new one once */
		bool lost = attempt == 0 && had_session &&
			    (st == 404 || (st == 400 && r.body && (strstr(r.body, "ession") != NULL)));
		if (lost) {
			http_resp_free(&r);
			mcp_reset(c);
			continue;
		}
		if (st != 200 && st != 202) {
			if (st > 0) {
				if (err && !*err)
					*err = body_detail(&r);
				logf_(c, st == 401 || st == 403 ? 2 : 1, "[SONORA] MCP %s -> HTTP %d: %.300s", tool, st,
				      r.body ? r.body : "");
			}
			http_resp_free(&r);
			if (st == 401 || st == 403)
				mcp_reset(c);
			return st;
		}
		cJSON *msg = mcp_extract(r.body, r.len, r.content_type, id);
		http_resp_free(&r);
		if (!msg) {
			if (err && !*err)
				*err = xstrdup("Epidemic Sound's MCP server sent an unexpected answer.");
			return 502;
		}
		st = mcp_tool_result(msg, result, err, retry_after);
		cJSON_Delete(msg);
		if (st != 200)
			logf_(c, st == 401 || st == 403 ? 2 : 1, "[SONORA] MCP %s -> %d: %.300s", tool, st,
			      err && *err ? *err : "");
		return st;
	}
	return 404;
}

/* ------------------------------------------------------------------ JSON-RPC answers */

static bool id_matches(const cJSON *msg, int id)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(msg, "id");
	if (cJSON_IsNumber(v))
		return (int)v->valuedouble == id;
	if (cJSON_IsString(v))
		return atoi(v->valuestring) == id;
	return false;
}

static bool is_answer(const cJSON *msg)
{
	return cJSON_IsObject(msg) && (cJSON_GetObjectItemCaseSensitive(msg, "result") ||
				       cJSON_GetObjectItemCaseSensitive(msg, "error"));
}

cJSON *mcp_extract(const char *body, size_t len, const char *content_type, int id)
{
	if (!body || !len)
		return NULL;
	const char *p = body;
	while (p < body + len && isspace((unsigned char)*p))
		p++;
	bool sse = (content_type && strstr(content_type, "event-stream")) || !strncmp(p, "event:", 6) ||
		   !strncmp(p, "data:", 5) || !strncmp(p, "id:", 3);
	if (!sse) {
		cJSON *j = cJSON_ParseWithLength(body, len);
		if (cJSON_IsArray(j)) { /* a batch: pick ours */
			cJSON *it;
			cJSON_ArrayForEach(it, j)
			if (is_answer(it) && id_matches(it, id)) {
				cJSON *out = cJSON_Duplicate(it, 1);
				cJSON_Delete(j);
				return out;
			}
			cJSON_Delete(j);
			return NULL;
		}
		if (is_answer(j))
			return j;
		cJSON_Delete(j);
		return NULL;
	}
	/* event stream: events separated by blank lines; data lines joined with \n */
	cJSON *fallback = NULL;
	struct sbuf data = {0};
	const char *end = body + len;
	for (const char *line = body; line <= end;) {
		const char *nl = memchr(line, '\n', (size_t)(end - line));
		const char *le = nl ? nl : end;
		size_t ll = (size_t)(le - line);
		if (ll && line[ll - 1] == '\r')
			ll--;
		if (ll == 0 || !nl) { /* end of an event */
			if (!nl && ll >= 5 && !strncmp(line, "data:", 5)) {
				const char *d = line + 5 + (ll > 5 && line[5] == ' ');
				if (data.len)
					sb_putn(&data, "\n", 1);
				sb_putn(&data, d, (size_t)(line + ll - d));
			}
			if (data.len) {
				cJSON *j = cJSON_Parse(data.s);
				if (is_answer(j) && id_matches(j, id)) {
					cJSON_Delete(fallback);
					sb_free(&data);
					return j;
				}
				if (is_answer(j) && !fallback && !cJSON_GetObjectItemCaseSensitive(j, "id"))
					fallback = j;
				else
					cJSON_Delete(j);
				data.len = 0;
				data.s[0] = 0;
			}
		} else if (ll >= 5 && !strncmp(line, "data:", 5)) {
			const char *d = line + 5 + (ll > 5 && line[5] == ' ');
			if (data.len)
				sb_putn(&data, "\n", 1);
			sb_putn(&data, d, (size_t)(line + ll - d));
		}
		if (!nl)
			break;
		line = nl + 1;
	}
	sb_free(&data);
	return fallback;
}

static int classify_code(const char *code, const char *text)
{
	if (code) {
		if (!strcmp(code, "UNAUTHENTICATED") || !strcmp(code, "UNAUTHORIZED"))
			return 401;
		if (!strcmp(code, "FORBIDDEN") || !strcmp(code, "PERMISSION_DENIED"))
			return 403;
		if (!strcmp(code, "NOT_FOUND"))
			return 404;
		if (!strcmp(code, "RETRY_LATER") || !strcmp(code, "SERVICE_UNAVAILABLE"))
			return 503;
		if (!strcmp(code, "RATE_LIMITED") || !strcmp(code, "TOO_MANY_REQUESTS"))
			return 429;
		if (!strcmp(code, "INTERNAL_SERVER_ERROR"))
			return 500;
	}
	if (text) {
		if (strstr(text, "RETRY_LATER"))
			return 503;
		if (strstr(text, "nauthori") || strstr(text, "nauthenticated") || strstr(text, " 401"))
			return 401;
		if (strstr(text, "orbidden") || strstr(text, " 403"))
			return 403;
		if (strstr(text, "ate limit") || strstr(text, "oo many requests") || strstr(text, " 429"))
			return 429;
		if (strstr(text, "ot found") || strstr(text, "NOT_FOUND"))
			return 404;
	}
	return 400;
}

/* GraphQL-style {"errors":[...]} inside a tool's text. Returns 0 when there's no error to report. */
static int graphql_errors(const char *text, char **err, int *retry_after)
{
	cJSON *j = cJSON_Parse(text);
	if (!cJSON_IsObject(j)) {
		cJSON_Delete(j);
		return 0;
	}
	const cJSON *errors = cJSON_GetObjectItemCaseSensitive(j, "errors");
	const cJSON *data = cJSON_GetObjectItemCaseSensitive(j, "data");
	const cJSON *first = cJSON_IsArray(errors) ? cJSON_GetArrayItem(errors, 0) : NULL;
	bool has_data = data && !cJSON_IsNull(data);
	if (has_data) { /* partial data: check that the top-level field isn't null */
		bool any = false;
		const cJSON *f;
		cJSON_ArrayForEach(f, data)
		if (!cJSON_IsNull(f))
			any = true;
		has_data = any;
	}
	if (!first || has_data) {
		cJSON_Delete(j);
		return 0;
	}
	const cJSON *m = cJSON_GetObjectItemCaseSensitive(first, "message");
	const cJSON *ext = cJSON_GetObjectItemCaseSensitive(first, "extensions");
	const cJSON *code = cJSON_GetObjectItemCaseSensitive(ext, "code");
	const cJSON *ra = cJSON_GetObjectItemCaseSensitive(ext, "retryAfterSeconds");
	int st = classify_code(cJSON_IsString(code) ? code->valuestring : NULL, cJSON_IsString(m) ? m->valuestring : NULL);
	if (retry_after && cJSON_IsNumber(ra))
		*retry_after = (int)ra->valuedouble;
	if (err && !*err && cJSON_IsString(m))
		*err = xstrdup(m->valuestring);
	cJSON_Delete(j);
	return st;
}

int mcp_tool_result(const cJSON *msg, char **result, char **err, int *retry_after)
{
	*result = NULL;
	const cJSON *e = cJSON_GetObjectItemCaseSensitive(msg, "error");
	if (e) {
		const cJSON *m = cJSON_GetObjectItemCaseSensitive(e, "message");
		const char *text = cJSON_IsString(m) ? m->valuestring : NULL;
		if (err && !*err && text)
			*err = xstrdup(text);
		return classify_code(NULL, text);
	}
	const cJSON *res = cJSON_GetObjectItemCaseSensitive(msg, "result");
	if (!cJSON_IsObject(res))
		return 502;
	struct sbuf t = {0};
	const cJSON *it;
	cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(res, "content"))
	{
		const cJSON *type = cJSON_GetObjectItemCaseSensitive(it, "type"),
			    *text = cJSON_GetObjectItemCaseSensitive(it, "text");
		if (cJSON_IsString(text) && (!cJSON_IsString(type) || !strcmp(type->valuestring, "text")))
			sb_puts(&t, text->valuestring);
	}
	if (!t.len) {
		const cJSON *sc = cJSON_GetObjectItemCaseSensitive(res, "structuredContent");
		if (sc) {
			char *s = cJSON_PrintUnformatted(sc);
			sb_puts(&t, s);
			free(s);
		}
	}
	char *text = sb_take(&t);
	if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(res, "isError"))) {
		int st = graphql_errors(text, err, retry_after);
		if (!st) {
			st = classify_code(NULL, text);
			if (err && !*err && *text) {
				*err = xstrdup(text);
				if (strlen(*err) > 200)
					strcpy(*err + 197, "...");
			}
		}
		free(text);
		return st;
	}
	int st = graphql_errors(text, err, retry_after);
	if (st) {
		free(text);
		return st;
	}
	*result = text;
	return 200;
}

/* ------------------------------------------------------------------ recordings */

char *mcp_title_case(const char *s)
{
	char *o = xstrdup(s ? s : "");
	bool start = true;
	for (char *p = o; *p; p++) {
		if (start && isalpha((unsigned char)*p))
			*p = (char)toupper((unsigned char)*p);
		start = *p == ' ' || *p == '/' || *p == '(';
	}
	return o;
}

static const char *str_of(const cJSON *o, const char *k)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

static bool parse_recording(const cJSON *rec, struct es_track *t)
{
	memset(t, 0, sizeof(*t));
	const char *id = str_of(rec, "id");
	if (!id || !*id)
		return false;
	t->id = xstrdup(id);
	t->title = xstrdup(str_of(rec, "title") ? str_of(rec, "title") : "Untitled");
	const cJSON *bpm = cJSON_GetObjectItemCaseSensitive(rec, "bpm");
	t->bpm = cJSON_IsNumber(bpm) ? bpm->valueint : 0;
	const char *cover = str_of(rec, "coverArtUrl");
	t->cover = mcp_cover_url(cover, MCP_COVER);
	if (!t->cover)
		t->cover = xstrdup(cover);

	/* artists: the main artists, in credit order, without repeats */
	struct sbuf a = {0};
	const cJSON *cr, *credits = cJSON_GetObjectItemCaseSensitive(rec, "credits");
	for (int pass = 0; pass < 2 && !a.len; pass++) {
		cJSON_ArrayForEach(cr, credits)
		{
			const char *role = str_of(cr, "role");
			const char *name = str_of(cJSON_GetObjectItemCaseSensitive(cr, "artist"), "name");
			if (!name || !*name)
				continue;
			if (pass == 0 && !(role && (!strcmp(role, "MAIN_ARTIST") || !strcmp(role, "FEATURED_ARTIST"))))
				continue;
			bool dup = false;
			for (const char *p = a.s; p && (p = strstr(p, name)); p += strlen(name))
				if ((p == a.s || p[-1] == ' ') && (p[strlen(name)] == 0 || p[strlen(name)] == ','))
					dup = true;
			if (dup)
				continue;
			if (a.len)
				sb_puts(&a, ", ");
			sb_puts(&a, name);
			if (pass == 1)
				break; /* no main artist listed: just the first credit */
		}
	}
	t->artists = a.len ? sb_take(&a) : xstrdup("Epidemic Sound");
	sb_free(&a);

	/* tags: first genre and first (main) mood; vocals from the vocal type */
	const cJSON *tag;
	int vocals = -1;
	cJSON_ArrayForEach(tag, cJSON_GetObjectItemCaseSensitive(rec, "tags"))
	{
		const char *name = str_of(tag, "displayName");
		const char *dim = str_of(cJSON_GetObjectItemCaseSensitive(tag, "dimension"), "name");
		if (!name || !dim)
			continue;
		if (!strcmp(dim, "genre") && !t->genre)
			t->genre = mcp_title_case(name);
		else if (!strcmp(dim, "mood") && !t->mood)
			t->mood = mcp_title_case(name);
		else if (!strcmp(dim, "vocal type"))
			vocals = strcmp(name, "no vocals") != 0;
	}
	if (!t->genre) /* fall back to a production genre such as "cinematic" */
		cJSON_ArrayForEach(tag, cJSON_GetObjectItemCaseSensitive(rec, "tags"))
		{
			const char *name = str_of(tag, "displayName");
			const char *dim = str_of(cJSON_GetObjectItemCaseSensitive(tag, "dimension"), "name");
			if (name && dim && !strcmp(dim, "production genre")) {
				t->genre = mcp_title_case(name);
				break;
			}
		}
	if (!t->mood)
		cJSON_ArrayForEach(tag, cJSON_GetObjectItemCaseSensitive(rec, "tags"))
		{
			const char *name = str_of(tag, "displayName");
			const char *dim = str_of(cJSON_GetObjectItemCaseSensitive(tag, "dimension"), "name");
			if (name && dim && !strcmp(dim, "mood advanced")) {
				t->mood = mcp_title_case(name);
				break;
			}
		}
	if (vocals < 0) {
		vocals = 0;
		const cJSON *stem;
		cJSON_ArrayForEach(stem, cJSON_GetObjectItemCaseSensitive(rec, "stems"))
		{
			const char *ty = str_of(stem, "type");
			if (ty && (!strcmp(ty, "VOCALS") || !strcmp(ty, "CLEAN_VOCALS")))
				vocals = 1;
		}
	}
	t->vocals = vocals == 1;
	return true;
}

static const cJSON *data_of(const cJSON *root)
{
	const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "data");
	return cJSON_IsObject(d) ? d : root;
}

bool mcp_parse_recordings(const char *json, struct es_tracks *out, char **end_cursor, bool *has_next)
{
	if (end_cursor)
		*end_cursor = NULL;
	if (has_next)
		*has_next = false;
	cJSON *root = cJSON_Parse(json ? json : "");
	if (!root)
		return false;
	const cJSON *d = data_of(root);
	const cJSON *conn = cJSON_GetObjectItemCaseSensitive(d, "recordings");
	bool wrapped = true; /* search nodes are {recording:{...}} */
	if (!conn) {
		conn = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(d, "recording"), "similarRecordings");
		wrapped = false;
	}
	if (!conn)
		conn = cJSON_GetObjectItemCaseSensitive(d, "similarRecordings"), wrapped = false;
	const cJSON *nodes = cJSON_GetObjectItemCaseSensitive(conn, "nodes");
	if (!cJSON_IsArray(nodes)) {
		cJSON_Delete(root);
		return false;
	}
	const cJSON *n;
	cJSON_ArrayForEach(n, nodes)
	{
		const cJSON *rec = cJSON_GetObjectItemCaseSensitive(n, "recording");
		if (!rec && !wrapped)
			rec = n;
		if (!rec)
			rec = n;
		struct es_track t;
		if (parse_recording(rec, &t)) {
			es_tracks_push(out, &t);
			es_track_free(&t);
		}
	}
	const cJSON *pi = cJSON_GetObjectItemCaseSensitive(conn, "pageInfo");
	const cJSON *hn = cJSON_GetObjectItemCaseSensitive(pi, "hasNextPage");
	const char *ec = str_of(pi, "endCursor");
	if (has_next)
		*has_next = cJSON_IsTrue(hn) && ec && *ec;
	if (end_cursor && ec && *ec)
		*end_cursor = xstrdup(ec);
	cJSON_Delete(root);
	return true;
}

int mcp_parse_total(const char *json)
{
	cJSON *root = cJSON_Parse(json ? json : "");
	const cJSON *conn = cJSON_GetObjectItemCaseSensitive(data_of(root), "recordings");
	const cJSON *t = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(conn, "meta"), "total");
	int total = cJSON_IsNumber(t) ? t->valueint : -1;
	if (total < 0 && conn) { /* no meta: count the nodes */
		const cJSON *nodes = cJSON_GetObjectItemCaseSensitive(conn, "nodes");
		if (cJSON_IsArray(nodes))
			total = cJSON_GetArraySize(nodes);
	}
	cJSON_Delete(root);
	return total;
}

bool mcp_parse_download(const char *json, char **url, int64_t *expires_unix)
{
	*url = NULL;
	*expires_unix = 0;
	cJSON *root = cJSON_Parse(json ? json : "");
	const cJSON *d = data_of(root);
	const cJSON *dl = cJSON_GetObjectItemCaseSensitive(d, "recordingDownload");
	const char *u = str_of(dl ? dl : d, "assetUrl");
	if (!u || strncmp(u, "https://", 8) != 0) {
		cJSON_Delete(root);
		return false;
	}
	*url = xstrdup(u);
	cJSON_Delete(root);
	const char *q = strchr(*url, '?');
	char *exp = q ? query_get(q + 1, "exp") : NULL;
	int64_t now = unix_now(), e = exp ? strtoll(exp, NULL, 10) : 0;
	free(exp);
	if (e > 100000000000LL) /* milliseconds */
		e /= 1000;
	if (e <= now || e > now + 7 * 24 * 3600)
		e = now + 9 * 60; /* the links last about ten minutes */
	*expires_unix = e;
	return true;
}

/* ------------------------------------------------------------------ arguments */

static void slug_filter(cJSON *filter, const char *name, cJSON *values)
{
	if (!cJSON_GetArraySize(values)) {
		cJSON_Delete(values);
		return;
	}
	cJSON *f = cJSON_AddObjectToObject(filter, name);
	cJSON_AddStringToObject(f, "matchType", "ANY");
	cJSON_AddItemToObject(f, "values", values);
}

char *mcp_search_args(const char *variant, bool instrumental, int bpm_min, int bpm_max, int first, const char *after)
{
	cJSON *a = cJSON_CreateObject();
	cJSON *genres = cJSON_CreateArray(), *moods = cJSON_CreateArray();
	char *term = NULL, *ext = NULL;
	for (const char *p = variant ? variant : ""; *p;) {
		const char *amp = strchr(p, '&');
		size_t n = amp ? (size_t)(amp - p) : strlen(p);
		const char *eq = memchr(p, '=', n);
		if (eq) {
			size_t kl = (size_t)(eq - p);
			char *v = url_decode(eq + 1, n - kl - 1);
			if (kl == 5 && !strncmp(p, "genre", 5))
				cJSON_AddItemToArray(genres, cJSON_CreateString(v));
			else if (kl == 4 && !strncmp(p, "mood", 4))
				cJSON_AddItemToArray(moods, cJSON_CreateString(v));
			else if (kl == 4 && !strncmp(p, "term", 4) && !term)
				term = xstrdup(v);
			else if (kl == 3 && !strncmp(p, "ext", 3) && !ext)
				ext = xstrdup(v);
			free(v);
		}
		p += n;
		if (*p == '&')
			p++;
	}
	if (ext && *ext) { /* sounds like this outside track (exactly one of term / externalID) */
		cJSON *x = cJSON_AddObjectToObject(cJSON_AddObjectToObject(a, "query"), "externalID");
		cJSON_AddStringToObject(x, "type", "SPOTIFY_TRACK");
		cJSON_AddStringToObject(x, "id", ext);
	} else if (term && *term) {
		cJSON_AddStringToObject(cJSON_AddObjectToObject(a, "query"), "term", term);
	}
	cJSON *filter = cJSON_CreateObject();
	slug_filter(filter, "taxonomySlugs", genres);
	slug_filter(filter, "moodSlugs", moods);
	if (instrumental)
		cJSON_AddBoolToObject(filter, "vocals", 0);
	if (bpm_min > 0 || bpm_max > 0) {
		cJSON *bpm = cJSON_AddObjectToObject(filter, "bpm");
		if (bpm_min > 0)
			cJSON_AddNumberToObject(bpm, "min", bpm_min);
		if (bpm_max > 0)
			cJSON_AddNumberToObject(bpm, "max", bpm_max);
	}
	if (cJSON_GetArraySize(filter))
		cJSON_AddItemToObject(a, "filter", filter);
	else
		cJSON_Delete(filter);
	cJSON *sort = cJSON_AddObjectToObject(a, "sort");
	cJSON_AddStringToObject(sort, "by", (term && *term) || (ext && *ext) ? "RELEVANCE" : "POPULARITY");
	cJSON_AddStringToObject(sort, "order", "DESCENDING");
	cJSON_AddNumberToObject(a, "first", first > 0 ? first : 50);
	if (after && *after)
		cJSON_AddStringToObject(a, "after", after);
	free(term);
	free(ext);
	char *s = cJSON_PrintUnformatted(a);
	cJSON_Delete(a);
	return s;
}

char *mcp_extrefs_args(const char *term, int first)
{
	struct sbuf b = {0};
	sb_puts(&b, "{\"term\":");
	sb_json_str(&b, term);
	sb_printf(&b, ",\"first\":%d}", first > 0 ? first : 3);
	return sb_take(&b);
}

int mcp_parse_extrefs(const char *json, char **ids, int max)
{
	cJSON *root = cJSON_Parse(json ? json : "");
	const cJSON *conn = cJSON_GetObjectItemCaseSensitive(data_of(root), "recordingsExternalReferences");
	const cJSON *n;
	int got = 0;
	cJSON_ArrayForEach(n, cJSON_GetObjectItemCaseSensitive(conn, "nodes"))
	{
		const char *id = str_of(n, "id"), *type = str_of(n, "type");
		if (got < max && id && *id && strlen(id) <= 40 && (!type || !strcmp(type, "SPOTIFY_TRACK")))
			ids[got++] = xstrdup(id);
	}
	cJSON_Delete(root);
	return got;
}

char *mcp_lookup_args(const char *id)
{
	struct sbuf b = {0};
	sb_puts(&b, "{\"first\":1,\"filter\":{\"recordingIDs\":[");
	sb_json_str(&b, id);
	sb_puts(&b, "]}}");
	return sb_take(&b);
}

char *mcp_similar_args(const char *id, int first, const char *after)
{
	struct sbuf b = {0};
	sb_puts(&b, "{\"id\":");
	sb_json_str(&b, id);
	sb_printf(&b, ",\"first\":%d", first > 0 ? first : 50);
	if (after && *after) {
		sb_puts(&b, ",\"after\":");
		sb_json_str(&b, after);
	}
	sb_putn(&b, "}", 1);
	return sb_take(&b);
}

char *mcp_download_args(const char *id)
{
	struct sbuf b = {0};
	sb_puts(&b, "{\"id\":");
	sb_json_str(&b, id);
	sb_puts(&b, ",\"options\":{\"fileType\":\"MP3\",\"stemType\":\"FULL\"}}");
	return sb_take(&b);
}

char *mcp_probe_args(const char *slug, bool mood)
{
	struct sbuf b = {0};
	sb_printf(&b, "{\"first\":1,\"filter\":{\"%s\":{\"matchType\":\"ANY\",\"values\":[", mood ? "moodSlugs" : "taxonomySlugs");
	sb_json_str(&b, slug);
	sb_puts(&b, "]}}}");
	return sb_take(&b);
}

char *mcp_cover_url(const char *url, const char *file)
{
	if (!url || !file)
		return NULL;
	const char *q = strchr(url, '?');
	size_t ul = q ? (size_t)(q - url) : strlen(url);
	/* ".../<W>x<H>.<ext>" */
	const char *slash = NULL;
	for (const char *p = url; p < url + ul; p++)
		if (*p == '/')
			slash = p;
	if (!slash)
		return NULL;
	const char *name = slash + 1, *dot = memchr(name, '.', (size_t)(url + ul - name));
	if (!dot)
		return NULL;
	const char *x = memchr(name, 'x', (size_t)(dot - name));
	if (!x || x == name || x + 1 == dot)
		return NULL;
	for (const char *p = name; p < dot; p++)
		if (p != x && !isdigit((unsigned char)*p))
			return NULL;
	struct sbuf b = {0};
	sb_putn(&b, url, (size_t)(name - url));
	sb_puts(&b, file);
	sb_puts(&b, url + ul); /* keep any query string */
	return sb_take(&b);
}
