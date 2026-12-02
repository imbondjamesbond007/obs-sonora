/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Vibes: the streamer's own mixes of style, mood, tempo and vocals (plus "sounds like <artist>"), saved by name.
   "Just Chatting" (slow and cozy, to talk over), "Gaming" (fast beats), "Cozy indie" ... */
#pragma once
#include "api.h"
#include "cJSON.h"
#include "util.h"

#define VIBE_MAX 12   /* saved vibes */
#define VIBE_PICKS 16 /* styles or moods per vibe */
#define VIBE_EXT 4    /* matched outside tracks for "sounds like" */
#define VIBE_SLOTS 6  /* hotkeys Vibe 1..6 */

enum vibe_tempo { TEMPO_ANY, TEMPO_SLOW, TEMPO_MEDIUM, TEMPO_FAST };

struct vibe {
	char *id, *name;
	char *like; /* "Artist One, Artist Two": artists or songs to sound like (may be NULL) */
	char *styles[VIBE_PICKS];
	int nstyles;
	char *moods[VIBE_PICKS];
	int nmoods;
	int tempo;   /* enum vibe_tempo */
	bool vocals; /* songs with singing allowed */
	/* Spotify track ids Epidemic Sound matched for `like`, and the text they were matched for */
	char *ext[VIBE_EXT];
	int next;
	char *ext_for;
};

struct vibes {
	struct vibe v[VIBE_MAX];
	int n;
	struct vibe draft; /* played from the builder without saving (id "draft") */
	bool has_draft;
};

void vibe_free(struct vibe *v);
void vibe_copy(struct vibe *dst, const struct vibe *src); /* dst must be empty */
/* {"id","name","like","styles":[],"moods":[],"tempo":"slow|medium|fast|any","vocals":bool,"ext":[],"extFor"}.
   Lenient: unknown fields ignored, lists capped, slugs must look like slugs. False if it isn't an object. */
bool vibe_from_json(const cJSON *j, struct vibe *v);
bool vibe_parse(const char *json, struct vibe *v);
void vibe_json(struct sbuf *b, const struct vibe *v);
const char *vibe_tempo_name(int tempo);
/* The BPM range a tempo stands for (0 = no limit). */
void vibe_bpm(int tempo, int *bpm_min, int *bpm_max);
/* True when `like` changed since the outside tracks were matched (or they never were). */
bool vibe_needs_match(const struct vibe *v);

void vibes_clear(struct vibes *l);
void vibes_seed(struct vibes *l); /* the starter vibes */
bool vibes_load(struct vibes *l, const char *json);
void vibes_json(struct sbuf *b, const struct vibes *l);
int vibes_find(const struct vibes *l, const char *id);
const struct vibe *vibes_get(const struct vibes *l, const char *id); /* saved or "draft" */
/* Saves (adds or replaces by id). A vibe without an id gets a new one. Returns its index, -1 when full. */
int vibes_put(struct vibes *l, const struct vibe *v);
bool vibes_remove(struct vibes *l, const char *id);

/* Styles offered in the builder (only the ones Epidemic Sound confirms are shown). */
struct style_def {
	const char *slug, *name, *group;
};
extern const struct style_def vibe_styles[];
extern const size_t vibe_style_count;
