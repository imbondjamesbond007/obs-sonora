/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SONORA player: chooses songs from Epidemic Sound, downloads and plays them through the engine, and keeps the
   state every UI (dock, overlay, mini widget) shows. One worker thread does all network I/O; one audio thread
   paces the output. All public functions are thread-safe. */
#pragma once
#include "api.h"
#include "engine.h"
#include "http.h"
#include <stdbool.h>
#include <stdint.h>

struct player_cfg {
	http_fn http;
	void *http_ud;
	/* audio out: stereo float, timestamps in now_ns() time */
	void (*output)(void *ud, const float *left, const float *right, uint32_t frames, uint32_t rate,
		       uint64_t ts_ns);
	void *output_ud;
	uint64_t (*now_ns)(void);
	bool (*open_url)(const char *url);
	/* host-side toggles the player doesn't own ("mini") */
	void (*host_cmd)(void *ud, const char *cmd);
	void *host_ud;
	/* optional diagnostics (never given secrets): level 0 info, 1 warning, 2 error */
	void (*log)(int level, const char *msg);
	const char *config_dir; /* settings, favourites, caches and encrypted secrets live here */
	int port;               /* local server port, for the sign-in redirect */
};

enum player_status {
	ST_SIGNIN,  /* not signed in */
	ST_IDLE,    /* signed in, nothing playing */
	ST_LOADING, /* fetching a song */
	ST_PLAYING,
	ST_PAUSED,
	ST_ERROR,
};

/* Plain snapshot for native UIs (the mini widget). */
struct player_view {
	enum player_status status;
	char title[256], artists[256], genre[96], mood[96], station[128], message[256];
	double position, duration;
	float levels[ENGINE_BANDS];
	uint32_t seq, cover_seq;
	bool favorite, shuffle, offline, has_track;
};

struct player;

struct player *player_create(const struct player_cfg *cfg);
void player_destroy(struct player *p);

/* Commands (async). name: toggle play pause next prev random fav shuffle instrumental similar favorites
   login logout genre_next genre_prev overlay mini option mood search find track favtrack vol code
   vibe <id>, vibe_slot <1-6>, vibe_play <json>, vibe_save <json>, vibe_delete <id> */
void player_cmd(struct player *p, const char *name, const char *arg);

void player_set_client_id(struct player *p, const char *client_id);
void player_set_api_key(struct player *p, const char *key); /* stored encrypted; "" clears */
bool player_has_api_key(struct player *p);
void player_set_fades(struct player *p, uint32_t skip_ms, uint32_t end_ms);

void player_view(struct player *p, struct player_view *v);
/* Copy of the current cover image. Returns false if none. */
bool player_cover(struct player *p, uint32_t *seq, unsigned char **data, size_t *len, char *ctype, size_t ctype_n);

/* JSON for the web UIs */
void player_state_json(struct player *p, struct sbuf *b);
void player_catalog_json(struct player *p, struct sbuf *b);
void player_favorites_json(struct player *p, struct sbuf *b);
void player_vibes_json(struct player *p, struct sbuf *b); /* {"vibes":[...],"draft":...,"slots":6,"max":12} */
void player_results_json(struct player *p, struct sbuf *b);
void player_history_json(struct player *p, struct sbuf *b);
bool player_overlay_enabled(struct player *p);
void player_set_mini_visible(struct player *p, bool on); /* the host reports the mini widget's state */

/* OAuth redirect landed on the local server. */
void player_auth_callback(struct player *p, const char *code, const char *state, const char *error);
