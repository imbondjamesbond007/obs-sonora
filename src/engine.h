/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Audio engine: plays in-memory MP3s with crossfades, smooth pause/resume, and live band levels.
   Thread-safe: engine_queue/engine_pause/... from any thread, engine_render from the audio thread. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ENGINE_BANDS 7

enum queue_mode {
	QUEUE_NOW,   /* crossfade quickly (skip, pick a song) */
	QUEUE_AFTER, /* crossfade into it as the current song ends */
};

struct engine;

struct engine_events {
	uint32_t started_tag; /* non-zero: the song with this tag just started (crossfade began) */
	bool ended;           /* the last queued song finished and nothing follows */
};

struct engine *engine_create(void);
void engine_destroy(struct engine *e);

/* Takes ownership of data (malloc'd). Returns false if it isn't a playable MP3 (data freed). Replaces any
   song already waiting in the queue. */
bool engine_queue(struct engine *e, unsigned char *data, size_t size, uint32_t tag, enum queue_mode mode);
bool engine_has_queued(struct engine *e);
void engine_clear_queued(struct engine *e);
void engine_stop(struct engine *e); /* fade out and drop everything */

void engine_set_paused(struct engine *e, bool paused); /* fades */
bool engine_is_paused(struct engine *e);               /* true once the pause fade has finished */
bool engine_is_idle(struct engine *e);                 /* nothing to play */
void engine_set_volume(struct engine *e, float v);    /* 0..1, smoothed */
void engine_set_fades(struct engine *e, uint32_t skip_ms, uint32_t end_ms);

/* Renders up to max frames of stereo float audio. Returns frames written (0 when idle/paused) and the sample
   rate via *rate. */
uint32_t engine_render(struct engine *e, float *left, float *right, uint32_t max, uint32_t *rate,
		       struct engine_events *ev);

/* Position/duration of the current song in seconds (0 if none), current tag. */
void engine_progress(struct engine *e, double *pos, double *dur, uint32_t *tag);
void engine_levels(struct engine *e, float out[ENGINE_BANDS]);

/* Total frames of an MP3 and its sample rate (scans frame headers only). */
bool mp3_probe(const unsigned char *data, size_t size, uint64_t *frames, int *rate, int *channels);
