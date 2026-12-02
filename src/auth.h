/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Epidemic Sound credentials: "Sign in with Epidemic Sound" (OAuth 2.0 + PKCE, the user's own subscription)
   or a developer API key. Secrets are stored encrypted for the Windows user (DPAPI), never in OBS settings
   and never sent to the browser UIs. */
#pragma once
#include "http.h"
#include "plat.h"
#include "util.h"
#include <stdint.h>

enum auth_mode { AUTH_NONE, AUTH_CONNECT, AUTH_APIKEY };

struct auth {
	plat_mutex_t m;
	char *client_id, *api_key, *user_id;
	char *access, *refresh;
	int64_t access_exp, refresh_exp; /* unix seconds; refresh_exp 0 = no expiry */
	bool no_offline;                 /* the account/app doesn't allow offline tokens: use "openid" */
	char *verifier, *state, *redirect;
	char *secrets_path;
	http_fn http;
	void *http_ud;
};

void auth_init(struct auth *a, const char *secrets_path, http_fn http, void *http_ud);
void auth_free(struct auth *a);
void auth_load(struct auth *a);
void auth_save(struct auth *a);

void auth_set_client_id(struct auth *a, const char *client_id);
void auth_set_api_key(struct auth *a, const char *key); /* "" clears */
bool auth_has_client_id(struct auth *a);
bool auth_has_api_key(struct auth *a);
enum auth_mode auth_mode(struct auth *a);

/* Starts sign-in: returns the URL to open in the browser (malloc'd), or NULL with *err set. */
char *auth_begin(struct auth *a, const char *redirect_uri, char **err);
/* Completes sign-in with the code from the redirect. */
bool auth_finish(struct auth *a, const char *code, const char *state, char **err);
/* Appends "Authorization: ..." (and partner user id) header lines, refreshing the token if needed.
   Returns false when not signed in / the session expired (*err set). */
bool auth_headers(struct auth *a, struct sbuf *headers, char **err);
/* Just "Authorization: Bearer <API key>" (for Epidemic Sound's MCP server). False without a key. */
bool auth_key_header(struct auth *a, struct sbuf *h);
/* Forces a refresh on the next request (after a 401). */
void auth_invalidate_access(struct auth *a);
void auth_sign_out(struct auth *a);
