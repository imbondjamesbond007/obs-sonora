/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Windows-only checks, run under Wine in CI and on real Windows: DPAPI secrets, the WinHTTP client against
   SONORA's own Winsock server, and the native mini widget (render, clicks, hide, persistence). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "../testutil.h"
#include "api.h"
#include "http.h"
#include "miniwin.h"
#include "plat.h"
#include "player.h"
#include "util.h"
#include "web.h"

static unsigned char *mp3;
static size_t mp3_n;
static char *png;
static size_t png_n;
static volatile LONG frames;

static bool fake(void *ud, const char *method, const char *url, const char *headers, const void *body, size_t n,
		 struct http_resp *r)
{
	(void)ud, (void)method, (void)headers, (void)body, (void)n;
	memset(r, 0, sizeof(*r));
	r->status = 200;
	if (strstr(url, "https://cdn.test/")) {
		r->len = png_n;
		r->body = malloc(png_n + 1);
		memcpy(r->body, png, png_n);
		r->content_type = xstrdup("image/png");
		return true;
	}
	if (strstr(url, "https://audio.test/")) {
		r->len = mp3_n;
		r->body = malloc(mp3_n + 1);
		memcpy(r->body, mp3, mp3_n);
		return true;
	}
	const char *b;
	if (strstr(url, "/download"))
		b = "{\"url\":\"https://audio.test/x.mp3\",\"expires\":\"2099-01-01T00:00:00Z\"}";
	else if (strstr(url, "/v0/tracks/search"))
		b = "{\"tracks\":[{\"id\":\"w1\",\"title\":\"Neon Pursuit (Extended Mix)\",\"mainArtists\":[\"Hara Noda\"],"
		    "\"genres\":[{\"id\":\"electronica\",\"name\":\"Electronica\"}],\"moods\":[{\"id\":\"epic\",\"name\":\"Epic\"}],"
		    "\"images\":{\"M\":\"https://cdn.test/w1.png\"}},{\"id\":\"w2\",\"title\":\"Second\",\"mainArtists\":[\"B\"],"
		    "\"images\":{\"M\":\"https://cdn.test/w2.png\"}}]}";
	else if (strstr(url, "/v0/tracks/parameters"))
		b = "{\"genres\":[{\"id\":\"electronica\",\"name\":\"Electronica\"}],\"moods\":[{\"id\":\"epic\",\"name\":\"Epic\"}]}";
	else
		b = "{}";
	r->body = xstrdup(b);
	r->len = strlen(b);
	return true;
}

static void out(void *ud, const float *l, const float *r, uint32_t n, uint32_t rate, uint64_t ts)
{
	(void)ud, (void)l, (void)r, (void)rate, (void)ts;
	InterlockedAdd(&frames, (LONG)n);
}

static bool wait_for(struct player *p, const char *needle, int ms)
{
	for (int t = 0; t < ms; t += 20) {
		struct sbuf b = {0};
		player_state_json(p, &b);
		bool ok = strstr(b.s, needle) != NULL;
		sb_free(&b);
		if (ok)
			return true;
		Sleep(20);
	}
	return false;
}

int main(void)
{
	char tmp[MAX_PATH];
	GetTempPathA(MAX_PATH, tmp);
	char dir[MAX_PATH];
	snprintf(dir, sizeof dir, "%ssonora-wintest-%lu", tmp, GetCurrentProcessId());
	CreateDirectoryA(dir, NULL);
	mp3 = (unsigned char *)read_file("tests/data/tone_a.mp3", &mp3_n);
	png = read_file("tests/data/cover_real.png", &png_n);
	CHECK(mp3 && png);

	/* DPAPI */
	size_t en = 0, dn = 0;
	unsigned char *enc = plat_protect((const unsigned char *)"secret-token", 12, &en);
	CHECK(enc && en > 12 && memcmp(enc, "secret-token", 12) != 0);
	unsigned char *dec = enc ? plat_unprotect(enc, en, &dn) : NULL;
	CHECK(dec && dn == 12 && memcmp(dec, "secret-token", 12) == 0);
	free(enc);
	free(dec);
	uint8_t rnd[16] = {0}, zero[16] = {0};
	CHECK(plat_random(rnd, sizeof rnd) && memcmp(rnd, zero, 16) != 0);

	/* local server + WinHTTP */
	char *err = NULL;
	struct web *w = web_start("data/web", dir, 47100, &err);
	CHECK(w != NULL);
	int port = web_port(w);
	char url[128];
	snprintf(url, sizeof url, "http://127.0.0.1:%d/api/state", port);
	struct http_resp r;
	CHECK(http_win_request(NULL, "GET", url, NULL, NULL, 0, &r));
	CHECK(r.status == 503);
	http_resp_free(&r);

	struct player_cfg cfg;
	memset(&cfg, 0, sizeof cfg);
	cfg.http = fake;
	cfg.output = out;
	cfg.now_ns = plat_now_ns;
	cfg.config_dir = dir;
	cfg.port = port;
	struct player *p = player_create(&cfg);
	web_set_player(w, p);
	CHECK(http_win_request(NULL, "GET", url, "Accept: application/json\r\n", NULL, 0, &r));
	CHECK(r.status == 200 && r.body && strstr(r.body, "\"status\":\"signin\""));
	http_resp_free(&r);
	snprintf(url, sizeof url, "http://127.0.0.1:%d/dock", port);
	CHECK(http_win_request(NULL, "GET", url, NULL, NULL, 0, &r));
	CHECK(r.status == 200 && r.body && strstr(r.body, "SONORA") && r.content_type && strstr(r.content_type, "text/html"));
	http_resp_free(&r);
	snprintf(url, sizeof url, "http://127.0.0.1:%d/api/cmd?name=toggle", port);
	CHECK(http_win_request(NULL, "POST", url, NULL, "", 0, &r));
	CHECK(r.status == 403); /* no access key */
	http_resp_free(&r);
	CHECK(!http_win_request(NULL, "GET", "http://127.0.0.1:1/unreachable", NULL, NULL, 0, &r));
	CHECK(r.error != NULL);
	http_resp_free(&r);

	/* play through the API-key path; the key is stored with DPAPI */
	player_set_api_key(p, "dev-key");
	player_cmd(p, "option", "mode-gaming");
	CHECK(wait_for(p, "\"status\":\"playing\"", 5000));
	Sleep(500);
	CHECK(frames > 10000);
	char sp[MAX_PATH];
	snprintf(sp, sizeof sp, "%s\\secrets.bin", dir);
	size_t sn = 0;
	char *sec = read_file(sp, &sn);
	CHECK(sec && sn > 0 && !strstr(sec, "dev-key")); /* encrypted at rest */
	free(sec);

	/* mini widget */
	struct miniwin *m = miniwin_create(dir);
	CHECK(m && miniwin_hwnd(m));
	miniwin_set_player(m, p);
	miniwin_show(m, true);
	Sleep(800);
	CHECK(miniwin_visible(m));
	HWND hw = (HWND)miniwin_hwnd(m);
	LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
	CHECK((ex & WS_EX_TOPMOST) && (ex & WS_EX_NOACTIVATE) && (ex & WS_EX_LAYERED) && (ex & WS_EX_TOOLWINDOW));
	CHECK(wait_for(p, "\"mini\":true", 2000));
	CHECK(miniwin_snapshot(m, L"build\\win\\mini_playing.png"));

	/* click Play/Pause (layout: s = 1 at 96 dpi -> play button centre ~ (159, 88)) */
	RECT rc;
	GetWindowRect(hw, &rc);
	float s = (float)(rc.bottom - rc.top) / 112.f;
	LPARAM at = MAKELPARAM((int)(159 * s), (int)(88 * s));
	SendMessageW(hw, WM_MOUSEMOVE, 0, at);
	SendMessageW(hw, WM_LBUTTONDOWN, MK_LBUTTON, at);
	SendMessageW(hw, WM_LBUTTONUP, 0, at);
	CHECK(wait_for(p, "\"status\":\"paused\"", 2000));
	Sleep(400);
	CHECK(miniwin_snapshot(m, L"build\\win\\mini_paused_hover.png"));
	/* click Next (~ (201, 88)) */
	LPARAM nx = MAKELPARAM((int)(201 * s), (int)(88 * s));
	struct player_view v0, v1;
	player_view(p, &v0);
	SendMessageW(hw, WM_LBUTTONDOWN, MK_LBUTTON, nx);
	SendMessageW(hw, WM_LBUTTONUP, 0, nx);
	for (int i = 0; i < 100; i++) {
		player_view(p, &v1);
		if (v1.seq != v0.seq)
			break;
		Sleep(30);
	}
	CHECK(v1.seq != v0.seq);
	CHECK(wait_for(p, "\"status\":\"playing\"", 2000)); /* next also resumes */

	/* hide and remember */
	miniwin_toggle(m);
	Sleep(300);
	CHECK(!miniwin_visible(m));
	CHECK(!IsWindowVisible(hw));
	miniwin_set_player(m, NULL);
	miniwin_destroy(m);
	char mp[MAX_PATH];
	snprintf(mp, sizeof mp, "%s\\mini.json", dir);
	char *mj = read_file(mp, NULL);
	CHECK(mj && strstr(mj, "\"visible\":false") && strstr(mj, "\"placed\":true"));
	free(mj);

	web_set_player(w, NULL);
	web_stop(w);
	player_destroy(p);
	http_win_shutdown();
	free(mp3);
	free(png);
	DONE();
}
