/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Audio engine: decoding, crossfades, pause fades, sample-rate changes, levels. */
#include "engine.h"
#include "testutil.h"
#include "util.h"
#include <math.h>

static unsigned char *load(const char *name, size_t *n)
{
	char p[256];
	snprintf(p, sizeof p, "tests/data/%s", name);
	return (unsigned char *)read_file(p, n);
}

static uint32_t run(struct engine *e, uint32_t frames, uint32_t *rate, struct engine_events *acc, double *peak)
{
	float L[1024], R[1024];
	uint32_t total = 0;
	memset(acc, 0, sizeof(*acc));
	while (total < frames) {
		struct engine_events ev;
		uint32_t want = frames - total > 1024 ? 1024 : frames - total;
		uint32_t n = engine_render(e, L, R, want, rate, &ev);
		if (ev.started_tag)
			acc->started_tag = ev.started_tag;
		if (ev.ended)
			acc->ended = true;
		for (uint32_t i = 0; i < n && peak; i++)
			if (fabs(L[i]) > *peak)
				*peak = fabs(L[i]);
		if (n == 0)
			break;
		total += n;
	}
	return total;
}

int main(void)
{
	size_t na, nb, nc;
	unsigned char *a = load("tone_a.mp3", &na), *b = load("tone_b.mp3", &nb), *c = load("tone_48k.mp3", &nc);
	CHECK(a && b && c);

	uint64_t frames;
	int rate, ch;
	CHECK(mp3_probe(a, na, &frames, &rate, &ch));
	CHECK(rate == 44100 && ch == 2);
	CHECK(frames > 44100 * 29 / 10 && frames < 44100 * 33 / 10); /* ~3 s (+ encoder padding) */
	CHECK(mp3_probe(c, nc, &frames, &rate, &ch) && rate == 48000 && ch == 1);
	CHECK(!mp3_probe((const unsigned char *)"not an mp3 at all, just text", 28, &frames, &rate, &ch));

	struct engine *e = engine_create();
	engine_set_fades(e, 700, 500); /* the test tones are only 3 s long */
	CHECK(engine_is_idle(e));
	uint32_t r = 0;
	struct engine_events ev;
	double peak = 0;
	CHECK(run(e, 4096, &r, &ev, NULL) == 0); /* idle renders nothing */
	CHECK(!ev.ended);

	unsigned char *bad = malloc(64);
	memset(bad, 0, 64);
	CHECK(!engine_queue(e, bad, 64, 9, QUEUE_NOW)); /* rejected, freed */

	unsigned char *ac = malloc(na);
	memcpy(ac, a, na);
	CHECK(engine_queue(e, ac, na, 1, QUEUE_NOW));
	CHECK(!engine_is_idle(e));
	uint32_t got = run(e, 44100, &r, &ev, &peak);
	CHECK(got == 44100 && r == 44100);
	CHECK(ev.started_tag == 1);
	CHECK(peak > 0.05);
	if (peak <= 0.05) fprintf(stderr, "peak=%f\n", peak);
	double pos, dur;
	uint32_t tag;
	engine_progress(e, &pos, &dur, &tag);
	CHECK(fabs(pos - 1.0) < 0.05 && dur > 2.9 && tag == 1);
	float lv[ENGINE_BANDS];
	engine_levels(e, lv);
	/* a 440 Hz tone: the 400 Hz band dominates the 12 kHz band */
	CHECK(lv[2] > 0.3f && lv[2] > lv[6]);

	/* pause fades to silence, then renders nothing; resume continues */
	engine_set_paused(e, true);
	peak = 0;
	run(e, 44100 / 2, &r, &ev, NULL);
	CHECK(engine_is_paused(e));
	CHECK(run(e, 2048, &r, &ev, NULL) == 0);
	engine_progress(e, &pos, &dur, NULL);
	double paused_pos = pos;
	engine_set_paused(e, false);
	CHECK(run(e, 4410, &r, &ev, NULL) == 4410);
	engine_progress(e, &pos, &dur, NULL);
	CHECK(pos > paused_pos);

	/* skip: crossfade into B right away */
	unsigned char *bc = malloc(nb);
	memcpy(bc, b, nb);
	CHECK(engine_queue(e, bc, nb, 2, QUEUE_NOW));
	run(e, 1024, &r, &ev, NULL);
	CHECK(ev.started_tag == 2);
	run(e, 44100, &r, &ev, NULL);
	engine_progress(e, &pos, &dur, &tag);
	CHECK(tag == 2 && pos > 0.9 && pos < 1.2);

	/* queue A to follow B: it starts during B's last seconds */
	ac = malloc(na);
	memcpy(ac, a, na);
	CHECK(engine_queue(e, ac, na, 3, QUEUE_AFTER));
	run(e, 1024, &r, &ev, NULL);
	CHECK(ev.started_tag == 0); /* not yet: B has ~2 s left */
	CHECK(engine_has_queued(e));
	run(e, 44100 * 2, &r, &ev, NULL);
	CHECK(ev.started_tag == 3);
	CHECK(!engine_has_queued(e));

	/* different sample rate: B is faded out first, then the 48 kHz song plays */
	unsigned char *cc = malloc(nc);
	memcpy(cc, c, nc);
	CHECK(engine_queue(e, cc, nc, 4, QUEUE_NOW));
	uint32_t seen48 = 0, started = 0;
	bool ended = false;
	for (int i = 0; i < 200; i++) {
		float L[1024], R[1024];
		uint32_t n = engine_render(e, L, R, 1024, &r, &ev);
		ended |= ev.ended;
		if (ev.started_tag == 4)
			started = 1;
		if (n && r == 48000)
			seen48 += n;
	}
	CHECK(started && seen48 > 48000);

	/* let it run out: one "ended" event, then idle */
	for (int i = 0; i < 400; i++) {
		run(e, 1024, &r, &ev, NULL);
		ended |= ev.ended;
	}
	CHECK(ended);
	CHECK(engine_is_idle(e));
	run(e, 1024, &r, &ev, NULL);
	CHECK(!ev.ended); /* reported only once */

	/* stop fades out and drops everything without an "ended" auto-advance */
	ac = malloc(na);
	memcpy(ac, a, na);
	engine_queue(e, ac, na, 5, QUEUE_NOW);
	run(e, 4096, &r, &ev, NULL);
	engine_stop(e);
	bool ended2 = false;
	for (int i = 0; i < 40; i++) {
		run(e, 1024, &r, &ev, NULL);
		ended2 |= ev.ended;
	}
	CHECK(engine_is_idle(e));
	CHECK(!ended2);

	/* volume */
	ac = malloc(na);
	memcpy(ac, a, na);
	engine_queue(e, ac, na, 6, QUEUE_NOW);
	engine_set_volume(e, 0);
	run(e, 44100, &r, &ev, NULL);
	peak = 0;
	run(e, 4096, &r, &ev, &peak);
	CHECK(peak < 0.001);
	engine_destroy(e);
	free(a);
	free(b);
	free(c);
	DONE();
}
