/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "engine.h"
#include "plat.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_FLOAT_OUTPUT
#define MINIMP3_ONLY_MP3
#include "minimp3.h"

struct deck {
	unsigned char *data;
	size_t size, pos, start;
	mp3dec_t dec;
	float pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
	int pcm_frames, pcm_pos, channels, rate;
	uint64_t done, total;
	float gain, target, step; /* per-frame gain ramp */
	bool ended;
	uint32_t tag;
	enum queue_mode mode;
};

struct biquad {
	float b0, b1, b2, a1, a2, z1, z2;
};

struct engine {
	plat_mutex_t m;
	struct deck *cur, *inc, *nxt; /* playing, fading in, waiting */
	uint32_t skip_ms, end_ms;
	float master, master_target, vol, vol_target;
	bool paused_req, ended_reported;
	/* levels */
	int lv_rate;
	struct biquad bands[ENGINE_BANDS];
	float lv[ENGINE_BANDS];
	double lv_acc[ENGINE_BANDS];
	uint32_t lv_n;
};

static const float band_hz[ENGINE_BANDS] = {60, 150, 400, 1000, 2500, 6000, 12000};

static size_t skip_id3(const unsigned char *d, size_t n)
{
	if (n >= 10 && d[0] == 'I' && d[1] == 'D' && d[2] == '3') {
		size_t sz = ((size_t)(d[6] & 0x7f) << 21) | ((size_t)(d[7] & 0x7f) << 14) | ((size_t)(d[8] & 0x7f) << 7) |
			    (d[9] & 0x7f);
		size_t skip = 10 + sz + ((d[5] & 0x10) ? 10 : 0);
		return skip < n ? skip : n;
	}
	return 0;
}

bool mp3_probe(const unsigned char *data, size_t size, uint64_t *frames, int *rate, int *channels)
{
	mp3dec_t dec;
	mp3dec_frame_info_t info;
	mp3dec_init(&dec);
	size_t pos = skip_id3(data, size);
	uint64_t total = 0;
	int r = 0, ch = 0, good = 0;
	while (pos < size) {
		int s = mp3dec_decode_frame(&dec, data + pos, (int)(size - pos > 0x7fffffff ? 0x7fffffff : size - pos),
					    NULL, &info);
		if (!info.frame_bytes)
			break;
		pos += (size_t)info.frame_bytes;
		if (s > 0) {
			total += (uint64_t)s;
			if (!r) {
				r = info.hz;
				ch = info.channels;
			}
			good++;
		}
	}
	if (!good || r <= 0)
		return false;
	*frames = total;
	*rate = r;
	*channels = ch;
	return true;
}

static void deck_free(struct deck *d)
{
	if (!d)
		return;
	free(d->data);
	free(d);
}

/* Decodes the next frame into d->pcm; returns false at the end. */
static bool deck_fill(struct deck *d)
{
	mp3dec_frame_info_t info;
	while (d->pos < d->size) {
		int s = mp3dec_decode_frame(&d->dec, d->data + d->pos, (int)(d->size - d->pos), d->pcm, &info);
		if (!info.frame_bytes)
			break;
		d->pos += (size_t)info.frame_bytes;
		if (s > 0) {
			d->pcm_frames = s;
			d->pcm_pos = 0;
			d->channels = info.channels;
			return true;
		}
	}
	d->ended = true;
	return false;
}

static inline bool deck_next(struct deck *d, float *l, float *r)
{
	if (d->pcm_pos >= d->pcm_frames && !deck_fill(d))
		return false;
	const float *p = d->pcm + (size_t)d->pcm_pos * (size_t)d->channels;
	*l = p[0];
	*r = d->channels > 1 ? p[1] : p[0];
	d->pcm_pos++;
	d->done++;
	return true;
}

static uint32_t ms_frames(const struct deck *d, uint32_t ms)
{
	uint32_t f = (uint32_t)((uint64_t)ms * (uint64_t)d->rate / 1000);
	return f ? f : 1;
}

static void ramp(struct deck *d, float target, uint32_t frames)
{
	d->target = target;
	d->step = (target - d->gain) / (float)(frames ? frames : 1);
}

struct engine *engine_create(void)
{
	struct engine *e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;
	plat_mutex_init(&e->m);
	e->skip_ms = 700;
	e->end_ms = 2500;
	e->master = 1;
	e->master_target = 1;
	e->vol = e->vol_target = 1;
	e->ended_reported = true;
	return e;
}

void engine_destroy(struct engine *e)
{
	if (!e)
		return;
	deck_free(e->cur);
	deck_free(e->inc);
	deck_free(e->nxt);
	plat_mutex_destroy(&e->m);
	free(e);
}

bool engine_queue(struct engine *e, unsigned char *data, size_t size, uint32_t tag, enum queue_mode mode)
{
	uint64_t frames;
	int rate, ch;
	if (!data || !mp3_probe(data, size, &frames, &rate, &ch)) {
		free(data);
		return false;
	}
	struct deck *d = calloc(1, sizeof(*d));
	if (!d) {
		free(data);
		return false;
	}
	d->data = data;
	d->size = size;
	d->start = d->pos = skip_id3(data, size);
	mp3dec_init(&d->dec);
	d->rate = rate;
	d->channels = ch;
	d->total = frames;
	d->tag = tag;
	d->mode = mode;
	plat_mutex_lock(&e->m);
	deck_free(e->nxt);
	e->nxt = d;
	e->ended_reported = false;
	plat_mutex_unlock(&e->m);
	return true;
}

bool engine_has_queued(struct engine *e)
{
	plat_mutex_lock(&e->m);
	bool r = e->nxt != NULL;
	plat_mutex_unlock(&e->m);
	return r;
}

void engine_clear_queued(struct engine *e)
{
	plat_mutex_lock(&e->m);
	deck_free(e->nxt);
	e->nxt = NULL;
	plat_mutex_unlock(&e->m);
}

void engine_stop(struct engine *e)
{
	plat_mutex_lock(&e->m);
	deck_free(e->nxt);
	e->nxt = NULL;
	if (e->cur)
		ramp(e->cur, 0, ms_frames(e->cur, 300));
	if (e->inc)
		ramp(e->inc, 0, ms_frames(e->inc, 300));
	e->ended_reported = true;
	plat_mutex_unlock(&e->m);
}

void engine_set_paused(struct engine *e, bool paused)
{
	plat_mutex_lock(&e->m);
	e->paused_req = paused;
	e->master_target = paused ? 0.f : 1.f;
	plat_mutex_unlock(&e->m);
}

bool engine_is_paused(struct engine *e)
{
	plat_mutex_lock(&e->m);
	bool r = e->paused_req && e->master <= 0.0001f;
	plat_mutex_unlock(&e->m);
	return r;
}

bool engine_is_idle(struct engine *e)
{
	plat_mutex_lock(&e->m);
	bool r = !e->cur && !e->inc && !e->nxt;
	plat_mutex_unlock(&e->m);
	return r;
}

void engine_set_volume(struct engine *e, float v)
{
	plat_mutex_lock(&e->m);
	e->vol_target = v < 0 ? 0 : v > 1 ? 1 : v;
	plat_mutex_unlock(&e->m);
}

void engine_set_fades(struct engine *e, uint32_t skip_ms, uint32_t end_ms)
{
	plat_mutex_lock(&e->m);
	e->skip_ms = skip_ms < 50 ? 50 : skip_ms;
	e->end_ms = end_ms < 50 ? 50 : end_ms;
	plat_mutex_unlock(&e->m);
}

static void levels_setup(struct engine *e, int rate)
{
	e->lv_rate = rate;
	for (int i = 0; i < ENGINE_BANDS; i++) {
		/* RBJ band-pass (constant 0 dB peak gain) */
		float f = band_hz[i] < rate * 0.45f ? band_hz[i] : rate * 0.45f;
		float w = 2.f * 3.14159265f * f / (float)rate, q = 1.1f, al = sinf(w) / (2 * q), a0 = 1 + al;
		struct biquad *b = &e->bands[i];
		b->b0 = al / a0;
		b->b1 = 0;
		b->b2 = -al / a0;
		b->a1 = -2 * cosf(w) / a0;
		b->a2 = (1 - al) / a0;
		b->z1 = b->z2 = 0;
	}
}

static inline float bq(struct biquad *b, float x)
{
	float y = b->b0 * x + b->z1;
	b->z1 = b->b1 * x - b->a1 * y + b->z2;
	b->z2 = b->b2 * x - b->a2 * y;
	return y;
}

/* Starts the waiting song if it's time. Called with the lock held. */
static void maybe_start_next(struct engine *e, struct engine_events *ev)
{
	struct deck *n = e->nxt;
	if (!n || e->inc)
		return;
	bool go = !e->cur || e->cur->ended || n->mode == QUEUE_NOW;
	if (!go && e->cur && e->cur->rate == n->rate) {
		uint64_t left = e->cur->total > e->cur->done ? e->cur->total - e->cur->done : 0;
		go = left <= ms_frames(e->cur, e->end_ms);
	}
	if (!go)
		return;
	if (e->cur && e->cur->rate != n->rate && !e->cur->ended) {
		/* can't mix two sample rates: fade the old one out first, then start */
		if (e->cur->target != 0)
			ramp(e->cur, 0, ms_frames(e->cur, e->skip_ms / 2));
		if (e->cur->gain > 0.0001f)
			return;
		e->cur->ended = true;
	}
	e->nxt = NULL;
	e->inc = n;
	uint32_t fade = ms_frames(n, n->mode == QUEUE_NOW ? e->skip_ms : e->end_ms);
	if (!e->cur || e->cur->ended) {
		fade = ms_frames(n, 120);
	} else {
		uint64_t left = e->cur->total > e->cur->done ? e->cur->total - e->cur->done : 0;
		if (n->mode == QUEUE_AFTER && left < fade)
			fade = (uint32_t)(left ? left : 1);
		ramp(e->cur, 0, fade);
	}
	n->gain = 0;
	ramp(n, 1, fade);
	ev->started_tag = n->tag;
}

uint32_t engine_render(struct engine *e, float *L, float *R, uint32_t max, uint32_t *rate, struct engine_events *ev)
{
	memset(ev, 0, sizeof(*ev));
	plat_mutex_lock(&e->m);
	maybe_start_next(e, ev);
	struct deck *a = e->cur, *b = e->inc;
	if ((!a && !b) || (e->paused_req && e->master <= 0.0001f)) {
		e->master = e->master_target;
		if (!a && !b && !e->nxt && !e->ended_reported) {
			e->ended_reported = true;
			ev->ended = true;
		}
		plat_mutex_unlock(&e->m);
		return 0;
	}
	int r = (b && (!a || a->ended || a->gain <= 0.0001f)) ? b->rate : (a ? a->rate : b->rate);
	if (r != e->lv_rate)
		levels_setup(e, r);
	float mstep = 1.f / (float)(r * 0.25f), vstep = 1.f / (float)(r * 0.2f);
	uint32_t i = 0;
	for (; i < max; i++) {
		float l = 0, rr = 0, x, y;
		bool any = false;
		if (a && !a->ended && a->rate == r) {
			if (deck_next(a, &x, &y)) {
				l += x * a->gain;
				rr += y * a->gain;
				any = true;
			}
			if (a->gain != a->target) {
				a->gain += a->step;
				if ((a->step > 0 && a->gain >= a->target) || (a->step < 0 && a->gain <= a->target))
					a->gain = a->target;
			}
		}
		if (b && !b->ended && b->rate == r) {
			if (deck_next(b, &x, &y)) {
				l += x * b->gain;
				rr += y * b->gain;
				any = true;
			}
			if (b->gain != b->target) {
				b->gain += b->step;
				if ((b->step > 0 && b->gain >= b->target) || (b->step < 0 && b->gain <= b->target))
					b->gain = b->target;
			}
		}
		if (e->master != e->master_target) {
			e->master += e->master_target > e->master ? mstep : -mstep;
			if (fabsf(e->master - e->master_target) < mstep)
				e->master = e->master_target;
		}
		if (e->vol != e->vol_target) {
			e->vol += e->vol_target > e->vol ? vstep : -vstep;
			if (fabsf(e->vol - e->vol_target) < vstep)
				e->vol = e->vol_target;
		}
		float g = e->master * e->vol;
		/* perceptual curve for volume */
		g = g * g;
		L[i] = l * g;
		R[i] = rr * g;
		float mono = (l + rr) * 0.5f;
		for (int k = 0; k < ENGINE_BANDS; k++) {
			float v = bq(&e->bands[k], mono);
			e->lv_acc[k] += (double)(v * v);
		}
		e->lv_n++;
		/* a fully faded-out or finished song is dropped */
		if (a && (a->ended || (a->gain <= 0.0001f && a->target == 0))) {
			if (b) {
				deck_free(a);
				e->cur = a = b;
				e->inc = b = NULL;
			} else if (a->ended || e->nxt == NULL) {
				deck_free(a);
				e->cur = a = NULL;
			}
		}
		if (b && (b->ended || (b->gain <= 0.0001f && b->target == 0))) {
			/* the incoming song was stopped (or ran out) while still fading in */
			deck_free(b);
			e->inc = b = NULL;
		}
		if (b && b->gain >= b->target && b->target == 1 && (!a || a->gain <= 0.0001f)) {
			deck_free(a);
			e->cur = a = b;
			e->inc = b = NULL;
		}
		if (!any && !a && !b)
			break;
		if (e->paused_req && e->master <= 0.0001f) {
			i++;
			break;
		}
		if (i + 1 < max && e->nxt && !e->inc) {
			maybe_start_next(e, ev);
			b = e->inc;
			if (b && b->rate != r)
				b = NULL; /* different rate: picked up on the next call */
		}
	}
	if (e->lv_n >= (uint32_t)(r / 40)) {
		for (int k = 0; k < ENGINE_BANDS; k++) {
			double rms = sqrt(e->lv_acc[k] / e->lv_n);
			double db = 20 * log10(rms + 1e-9);
			double v = (db + 54) / 42; /* -54 dB .. -12 dB -> 0..1 */
			e->lv[k] = (float)(v < 0 ? 0 : v > 1 ? 1 : v);
			e->lv_acc[k] = 0;
		}
		e->lv_n = 0;
	}
	*rate = (uint32_t)r;
	plat_mutex_unlock(&e->m);
	return i;
}

void engine_progress(struct engine *e, double *pos, double *dur, uint32_t *tag)
{
	plat_mutex_lock(&e->m);
	struct deck *d = e->inc && (!e->cur || e->inc->gain >= 0.5f) ? e->inc : e->cur;
	if (!d)
		d = e->inc;
	*pos = d ? (double)d->done / d->rate : 0;
	*dur = d ? (double)d->total / d->rate : 0;
	if (tag)
		*tag = d ? d->tag : 0;
	plat_mutex_unlock(&e->m);
}

void engine_levels(struct engine *e, float out[ENGINE_BANDS])
{
	plat_mutex_lock(&e->m);
	bool silent = (!e->cur && !e->inc) || e->master <= 0.0001f;
	for (int k = 0; k < ENGINE_BANDS; k++)
		out[k] = silent ? 0 : e->lv[k] * (e->master > 1 ? 1 : e->master);
	plat_mutex_unlock(&e->m);
}
