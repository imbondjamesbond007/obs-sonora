/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "auth.h"
#include "api.h"
#include "cJSON.h"
#include "sha256.h"
#include <stdlib.h>
#include <string.h>

void auth_init(struct auth *a, const char *secrets_path, http_fn http, void *http_ud)
{
	memset(a, 0, sizeof(*a));
	plat_mutex_init(&a->m);
	a->secrets_path = xstrdup(secrets_path);
	a->http = http;
	a->http_ud = http_ud;
}

static void clear_tokens(struct auth *a)
{
	free(a->access);
	free(a->refresh);
	a->access = a->refresh = NULL;
	a->access_exp = a->refresh_exp = 0;
}

void auth_free(struct auth *a)
{
	clear_tokens(a);
	free(a->client_id);
	free(a->api_key);
	free(a->user_id);
	free(a->verifier);
	free(a->state);
	free(a->redirect);
	free(a->secrets_path);
	plat_mutex_destroy(&a->m);
	memset(a, 0, sizeof(*a));
}

/* string field, or NULL when missing or empty */
static const char *js(const cJSON *o, const char *k)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsString(v) && v->valuestring[0] ? v->valuestring : NULL;
}

/* copy of s without surrounding whitespace/quotes (pasted keys often carry a space or line break) */
static char *trimmed(const char *s)
{
	if (!s)
		return NULL;
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == '"' || *s == '\'')
		s++;
	size_t n = strlen(s);
	while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == '"' ||
		     s[n - 1] == '\''))
		n--;
	return n ? xstrndup(s, n) : NULL;
}

void auth_load(struct auth *a)
{
	size_t n, pn;
	char *blob = a->secrets_path ? read_file(a->secrets_path, &n) : NULL;
	unsigned char *plain = blob ? plat_unprotect((unsigned char *)blob, n, &pn) : NULL;
	free(blob);
	cJSON *j = plain ? cJSON_Parse((char *)plain) : NULL;
	free(plain);
	plat_mutex_lock(&a->m);
	if (j) {
		str_set(&a->access, js(j, "access"));
		str_set(&a->refresh, js(j, "refresh"));
		char *k = trimmed(js(j, "api_key")); /* keys saved by 0.2.0 may carry a pasted space */
		free(a->api_key);
		a->api_key = k;
		str_set(&a->user_id, js(j, "user_id"));
		const cJSON *ae = cJSON_GetObjectItemCaseSensitive(j, "access_exp");
		const cJSON *re = cJSON_GetObjectItemCaseSensitive(j, "refresh_exp");
		a->access_exp = cJSON_IsNumber(ae) ? (int64_t)ae->valuedouble : 0;
		a->refresh_exp = cJSON_IsNumber(re) ? (int64_t)re->valuedouble : 0;
		a->no_offline = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "no_offline"));
		cJSON_Delete(j);
	}
	if (!a->user_id) { /* anonymous, stable id for x-partner-user-id */
		uint8_t r[12];
		plat_random(r, sizeof r);
		a->user_id = hex_encode(r, sizeof r);
	}
	plat_mutex_unlock(&a->m);
}

/* caller holds the lock */
static void save_locked(struct auth *a)
{
	if (!a->secrets_path)
		return;
	struct sbuf b = {0};
	sb_puts(&b, "{\"access\":");
	sb_json_str(&b, a->access);
	sb_puts(&b, ",\"refresh\":");
	sb_json_str(&b, a->refresh);
	sb_puts(&b, ",\"api_key\":");
	sb_json_str(&b, a->api_key);
	sb_puts(&b, ",\"user_id\":");
	sb_json_str(&b, a->user_id);
	sb_printf(&b, ",\"access_exp\":%lld,\"refresh_exp\":%lld,\"no_offline\":%s}", (long long)a->access_exp,
		  (long long)a->refresh_exp, a->no_offline ? "true" : "false");
	size_t en;
	unsigned char *enc = plat_protect((unsigned char *)b.s, b.len, &en);
	if (enc)
		write_file(a->secrets_path, enc, en);
	free(enc);
	memset(b.s, 0, b.len);
	sb_free(&b);
}

void auth_save(struct auth *a)
{
	plat_mutex_lock(&a->m);
	save_locked(a);
	plat_mutex_unlock(&a->m);
}

void auth_set_client_id(struct auth *a, const char *raw)
{
	char *id = trimmed(raw);
	plat_mutex_lock(&a->m);
	if (!str_eq(a->client_id, id))
		str_set(&a->client_id, id);
	plat_mutex_unlock(&a->m);
	free(id);
}

void auth_set_api_key(struct auth *a, const char *raw)
{
	char *key = trimmed(raw);
	plat_mutex_lock(&a->m);
	str_set(&a->api_key, key);
	save_locked(a);
	plat_mutex_unlock(&a->m);
	if (key)
		memset(key, 0, strlen(key));
	free(key);
}

bool auth_has_client_id(struct auth *a)
{
	plat_mutex_lock(&a->m);
	bool r = a->client_id && *a->client_id;
	plat_mutex_unlock(&a->m);
	return r;
}

bool auth_has_api_key(struct auth *a)
{
	plat_mutex_lock(&a->m);
	bool r = a->api_key && *a->api_key;
	plat_mutex_unlock(&a->m);
	return r;
}

static bool connect_alive(struct auth *a)
{
	int64_t now = unix_now();
	if (a->refresh && (a->refresh_exp == 0 || a->refresh_exp > now + 5))
		return true;
	return a->access && a->access_exp > now + 5;
}

enum auth_mode auth_mode(struct auth *a)
{
	plat_mutex_lock(&a->m);
	enum auth_mode m = connect_alive(a) ? AUTH_CONNECT : (a->api_key ? AUTH_APIKEY : AUTH_NONE);
	plat_mutex_unlock(&a->m);
	return m;
}

char *auth_begin(struct auth *a, const char *redirect_uri, char **err)
{
	plat_mutex_lock(&a->m);
	if (!a->client_id) {
		plat_mutex_unlock(&a->m);
		*err = xstrdup("Add your Client ID from the Epidemic Sound Developer Portal in SONORA's settings first.");
		return NULL;
	}
	uint8_t rnd[32], st[16];
	plat_random(rnd, sizeof rnd);
	plat_random(st, sizeof st);
	char *verifier, *challenge;
	pkce_from_random(rnd, &verifier, &challenge);
	free(a->verifier);
	free(a->state);
	a->verifier = verifier;
	a->state = hex_encode(st, sizeof st);
	str_set(&a->redirect, redirect_uri);
	struct sbuf u = {0};
	sb_puts(&u, ES_AUTH_URL "?response_type=code&client_id=");
	sb_urlenc(&u, a->client_id);
	sb_puts(&u, "&redirect_uri=");
	sb_urlenc(&u, redirect_uri);
	sb_puts(&u, "&scope=");
	sb_urlenc(&u, a->no_offline ? "openid" : "openid offline_access");
	sb_puts(&u, "&code_challenge_method=S256&code_challenge=");
	sb_puts(&u, challenge);
	sb_puts(&u, "&state=");
	sb_puts(&u, a->state);
	free(challenge);
	plat_mutex_unlock(&a->m);
	return sb_take(&u);
}

/* POST to the token endpoint; caller holds the lock. */
static bool token_call(struct auth *a, const char *form, char **err)
{
	struct http_resp r = {0};
	bool ok = a->http(a->http_ud, "POST", ES_TOKEN_URL, "Content-Type: application/x-www-form-urlencoded\r\n", form,
			  strlen(form), &r);
	if (!ok) {
		*err = xstrdup(r.error ? r.error : "Can't reach Epidemic Sound's sign-in server.");
		http_resp_free(&r);
		return false;
	}
	char *access = NULL, *refresh = NULL, *e = NULL;
	int ei = 0, rei = 0;
	if (!es_parse_token(r.body, &access, &refresh, &ei, &rei, &e)) {
		*err = e;
		http_resp_free(&r);
		return false;
	}
	http_resp_free(&r);
	int64_t now = unix_now();
	free(a->access);
	a->access = access;
	a->access_exp = now + ei;
	if (refresh) {
		free(a->refresh);
		a->refresh = refresh;
		a->refresh_exp = rei > 0 ? now + rei : 0;
	}
	save_locked(a);
	return true;
}

bool auth_finish(struct auth *a, const char *code, const char *state, char **err)
{
	plat_mutex_lock(&a->m);
	if (!a->verifier || !a->state || !str_eq(state, a->state)) {
		plat_mutex_unlock(&a->m);
		*err = xstrdup("This sign-in link is out of date. Click Sign in again.");
		return false;
	}
	struct sbuf f = {0};
	sb_puts(&f, "grant_type=authorization_code&code=");
	sb_urlenc(&f, code);
	sb_puts(&f, "&redirect_uri=");
	sb_urlenc(&f, a->redirect);
	sb_puts(&f, "&client_id=");
	sb_urlenc(&f, a->client_id);
	sb_puts(&f, "&code_verifier=");
	sb_urlenc(&f, a->verifier);
	bool ok = token_call(a, f.s, err);
	sb_free(&f);
	if (!ok && *err && strstr(*err, "ffline")) {
		/* "Offline tokens not allowed": remember and ask for a normal session next time */
		a->no_offline = true;
		save_locked(a);
	}
	free(a->verifier);
	free(a->state);
	a->verifier = a->state = NULL;
	plat_mutex_unlock(&a->m);
	return ok;
}

bool auth_headers(struct auth *a, struct sbuf *h, char **err)
{
	plat_mutex_lock(&a->m);
	int64_t now = unix_now();
	if (a->refresh || a->access) {
		if (!a->access || a->access_exp <= now + 20) {
			bool can_refresh = a->refresh && (a->refresh_exp == 0 || a->refresh_exp > now + 5) && a->client_id;
			bool ok = false;
			if (can_refresh) {
				struct sbuf f = {0};
				sb_puts(&f, "grant_type=refresh_token&client_id=");
				sb_urlenc(&f, a->client_id);
				sb_puts(&f, "&refresh_token=");
				sb_urlenc(&f, a->refresh);
				char *e = NULL;
				ok = token_call(a, f.s, &e);
				sb_free(&f);
				if (!ok && e && (strstr(e, "nvalid") || strstr(e, "xpired") || strstr(e, "not active"))) {
					clear_tokens(a); /* the session is gone: sign in again */
					save_locked(a);
				}
				free(e);
			}
			if (!ok && !(a->access && a->access_exp > now + 5)) {
				if (!a->api_key) {
					bool had = a->refresh != NULL;
					plat_mutex_unlock(&a->m);
					*err = xstrdup(had ? "Can't refresh your Epidemic Sound session right now."
							   : "Your Epidemic Sound session ended. Sign in again.");
					return false;
				}
				goto apikey;
			}
		}
		sb_printf(h, "Authorization: Bearer %s\r\n", a->access);
		plat_mutex_unlock(&a->m);
		return true;
	}
apikey:
	if (a->api_key) {
		sb_printf(h, "Authorization: Bearer %s\r\nx-partner-user-id: %s\r\n", a->api_key, a->user_id);
		plat_mutex_unlock(&a->m);
		return true;
	}
	plat_mutex_unlock(&a->m);
	*err = xstrdup("Sign in with Epidemic Sound to start the music.");
	return false;
}

bool auth_key_header(struct auth *a, struct sbuf *h)
{
	plat_mutex_lock(&a->m);
	bool ok = a->api_key && *a->api_key;
	if (ok)
		sb_printf(h, "Authorization: Bearer %s\r\n", a->api_key);
	plat_mutex_unlock(&a->m);
	return ok;
}

void auth_invalidate_access(struct auth *a)
{
	plat_mutex_lock(&a->m);
	a->access_exp = 0;
	plat_mutex_unlock(&a->m);
}

void auth_sign_out(struct auth *a)
{
	plat_mutex_lock(&a->m);
	if (a->refresh && a->client_id && a->http) {
		struct sbuf f = {0};
		sb_puts(&f, "client_id=");
		sb_urlenc(&f, a->client_id);
		sb_puts(&f, "&refresh_token=");
		sb_urlenc(&f, a->refresh);
		struct http_resp r = {0};
		a->http(a->http_ud, "POST",
			"https://login.epidemicsound.com/auth/realms/accounts/protocol/openid-connect/logout",
			"Content-Type: application/x-www-form-urlencoded\r\n", f.s, f.len, &r);
		http_resp_free(&r);
		sb_free(&f);
	}
	clear_tokens(a);
	save_locked(a);
	plat_mutex_unlock(&a->m);
}
