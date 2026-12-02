/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "web.h"
#include "cJSON.h"
#include "httpd.h"
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct web {
	struct httpd *srv;
	plat_mutex_t m;
	struct player *p;
	char *web_dir;
	char token[40];
};

static void load_token(struct web *w, const char *config_dir)
{
	struct sbuf f = {0};
	sb_printf(&f, "%s/server.json", config_dir ? config_dir : ".");
	char *s = read_file(f.s, NULL);
	cJSON *j = s ? cJSON_Parse(s) : NULL;
	const cJSON *k = j ? cJSON_GetObjectItemCaseSensitive(j, "key") : NULL;
	if (cJSON_IsString(k) && strlen(k->valuestring) >= 16 && strlen(k->valuestring) < sizeof w->token) {
		snprintf(w->token, sizeof w->token, "%s", k->valuestring);
	} else {
		uint8_t r[16];
		plat_random(r, sizeof r);
		char *h = hex_encode(r, sizeof r);
		snprintf(w->token, sizeof w->token, "%s", h);
		free(h);
		struct sbuf o = {0};
		sb_printf(&o, "{\"key\":\"%s\"}", w->token);
		write_file(f.s, o.s, o.len);
		sb_free(&o);
	}
	cJSON_Delete(j);
	free(s);
	sb_free(&f);
}

static void serve_file(struct web *w, const char *name, struct httpd_resp *r)
{
	struct sbuf f = {0};
	sb_printf(&f, "%s/%s", w->web_dir, name);
	size_t n = 0;
	char *d = read_file(f.s, &n);
	sb_free(&f);
	if (!d) {
		r->status = 404;
		sb_puts(&r->body, "SONORA's web files are missing. Reinstall the plugin.");
		return;
	}
	r->bin = (unsigned char *)d;
	r->bin_len = n;
	snprintf(r->ctype, sizeof r->ctype, "text/html; charset=utf-8");
	/* the pages only talk to this server */
	snprintf(r->extra, sizeof r->extra,
		 "Content-Security-Policy: default-src 'self'; img-src 'self' data: https:; style-src 'self' 'unsafe-inline'; "
		 "script-src 'self' 'unsafe-inline'\r\n");
}

static void json(struct httpd_resp *r)
{
	snprintf(r->ctype, sizeof r->ctype, "application/json; charset=utf-8");
}

static void callback_page(struct httpd_resp *r, bool ok)
{
	snprintf(r->ctype, sizeof r->ctype, "text/html; charset=utf-8");
	sb_puts(&r->body,
		"<!DOCTYPE html><meta charset=utf-8><title>SONORA</title><style>body{margin:0;height:100vh;display:grid;"
		"place-items:center;background:#0b0b10;color:#e8e8f0;font:16px 'Segoe UI',system-ui,sans-serif}"
		".c{padding:40px 48px;border-radius:18px;background:linear-gradient(160deg,#16161f,#0e0e14);"
		"box-shadow:0 0 0 1px rgba(139,92,246,.25) inset,0 30px 80px -20px rgba(0,0,0,.7);text-align:center}"
		"h1{margin:0 0 8px;font-size:15px;letter-spacing:.32em;background:linear-gradient(90deg,#a78bfa,#22d3ee);"
		"-webkit-background-clip:text;color:transparent}p{margin:6px 0;color:#a0a0b4}</style>"
		"<div class=c><h1>SONORA</h1><p id=m>");
	sb_puts(&r->body, ok ? "Finishing sign-in&hellip;" : "Sign-in was cancelled.");
	sb_puts(&r->body, "</p></div>");
	if (ok)
		sb_puts(&r->body,
			"<script>let n=0;const t=setInterval(async()=>{n++;try{const s=await(await fetch('/api/state')).json();"
			"if(s.account==='connect'){m.textContent='You\\u2019re signed in. You can close this tab and go back to OBS.';"
			"clearInterval(t)}else if(s.message&&!s.signingIn){m.textContent=s.message;clearInterval(t)}}catch(e){}"
			"if(n>40){m.textContent='Still waiting. Check SONORA in OBS.';clearInterval(t)}},500)</script>");
}

static void handler(void *ud, const struct httpd_req *q, struct httpd_resp *r)
{
	struct web *w = ud;
	bool get = str_eq(q->method, "GET") || str_eq(q->method, "HEAD");

	if (get && (str_eq(q->path, "/dock") || str_eq(q->path, "/dock/"))) {
		serve_file(w, "dock.html", r);
		return;
	}
	if (get && (str_eq(q->path, "/overlay") || str_eq(q->path, "/overlay/"))) {
		serve_file(w, "overlay.html", r);
		return;
	}
	if (get && str_eq(q->path, "/")) {
		sb_puts(&r->body, "SONORA is running. Open the SONORA dock in OBS.");
		return;
	}

	plat_mutex_lock(&w->m);
	struct player *p = w->p;
	if (!p) {
		plat_mutex_unlock(&w->m);
		r->status = 503;
		json(r);
		sb_puts(&r->body, "{\"error\":\"Add the SONORA source to a scene to start.\"}");
		return;
	}

	if (get && str_eq(q->path, "/events")) {
		r->sse = true;
		snprintf(r->ctype, sizeof r->ctype, "text/event-stream");
	} else if (get && str_eq(q->path, "/api/state")) {
		json(r);
		player_state_json(p, &r->body);
	} else if (get && str_eq(q->path, "/api/catalog")) {
		json(r);
		player_catalog_json(p, &r->body);
	} else if (get && str_eq(q->path, "/api/favorites")) {
		json(r);
		player_favorites_json(p, &r->body);
	} else if (get && str_eq(q->path, "/api/results")) {
		json(r);
		player_results_json(p, &r->body);
	} else if (get && str_eq(q->path, "/api/history")) {
		json(r);
		player_history_json(p, &r->body);
	} else if (get && str_eq(q->path, "/api/vibes")) {
		json(r);
		player_vibes_json(p, &r->body);
	} else if (get && str_eq(q->path, "/cover")) {
		unsigned char *d = NULL;
		size_t n = 0;
		char ct[64] = "image/jpeg";
		if (player_cover(p, NULL, &d, &n, ct, sizeof ct)) {
			r->bin = d;
			r->bin_len = n;
			snprintf(r->ctype, sizeof r->ctype, "%s", ct);
		} else {
			r->status = 404;
		}
	} else if (str_eq(q->method, "POST") && str_eq(q->path, "/api/cmd")) {
		char *k = query_get(q->query, "k"), *name = query_get(q->query, "name"), *arg = query_get(q->query, "arg");
		char expect[80], alt[80];
		snprintf(expect, sizeof expect, "http://127.0.0.1:%d", httpd_port(w->srv));
		snprintf(alt, sizeof alt, "http://localhost:%d", httpd_port(w->srv));
		bool origin_ok = !q->origin || str_eq(q->origin, expect) || str_eq(q->origin, alt);
		if (!k || !str_eq(k, w->token) || !origin_ok || !name) {
			r->status = 403;
			sb_puts(&r->body, "missing or wrong access key");
		} else {
			player_cmd(p, name, arg);
			r->status = 204;
		}
		free(k);
		free(name);
		free(arg);
	} else if (get && str_eq(q->path, "/callback")) {
		char *code = query_get(q->query, "code"), *state = query_get(q->query, "state"),
		     *error = query_get(q->query, "error");
		player_auth_callback(p, code, state, error);
		callback_page(r, code && !error);
		free(code);
		free(state);
		free(error);
	} else {
		r->status = 404;
		sb_puts(&r->body, "not found");
	}
	plat_mutex_unlock(&w->m);
}

static void sse(void *ud, struct sbuf *payload)
{
	struct web *w = ud;
	plat_mutex_lock(&w->m);
	if (w->p)
		player_state_json(w->p, payload);
	else
		sb_puts(payload, "{\"v\":1,\"status\":\"nosource\"}");
	plat_mutex_unlock(&w->m);
}

struct web *web_start(const char *web_dir, const char *config_dir, int port, char **err)
{
	struct web *w = calloc(1, sizeof(*w));
	if (!w)
		return NULL;
	plat_mutex_init(&w->m);
	w->web_dir = xstrdup(web_dir);
	load_token(w, config_dir);
	w->srv = httpd_start(port, 20, handler, sse, w, err);
	if (!w->srv) {
		free(w->web_dir);
		plat_mutex_destroy(&w->m);
		free(w);
		return NULL;
	}
	return w;
}

void web_stop(struct web *w)
{
	if (!w)
		return;
	httpd_stop(w->srv);
	free(w->web_dir);
	plat_mutex_destroy(&w->m);
	free(w);
}

void web_set_player(struct web *w, struct player *p)
{
	if (!w)
		return;
	plat_mutex_lock(&w->m);
	w->p = p;
	plat_mutex_unlock(&w->m);
}

int web_port(struct web *w)
{
	return w ? httpd_port(w->srv) : 0;
}

char *web_dock_url(struct web *w)
{
	struct sbuf b = {0};
	sb_printf(&b, "http://127.0.0.1:%d/dock?k=%s", web_port(w), w ? w->token : "");
	return sb_take(&b);
}

char *web_overlay_url(struct web *w)
{
	struct sbuf b = {0};
	sb_printf(&b, "http://127.0.0.1:%d/overlay", web_port(w));
	return sb_take(&b);
}
