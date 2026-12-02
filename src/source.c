/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The "SONORA" OBS audio source: owns a player, its hotkeys and settings, and wires the module-wide local server
   and mini widget to the most recently created SONORA source. */
#include "sonora.h"
#include "http.h"
#include "miniwin.h"
#include "plat.h"
#include "player.h"
#include "util.h"
#include "web.h"
#include <obs-module.h>
#include <sys/stat.h>
#include <util/platform.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define SONORA_PORT 45823

struct hk_def {
	const char *name, *desc, *cmd, *arg, *key;
	bool ctrl, alt, shift;
};

static const struct hk_def HK[] = {
	{"sonora.toggle", "Play / Pause", "toggle", NULL, "OBS_KEY_SPACE", true, true, false},
	{"sonora.next", "Next song", "next", NULL, "OBS_KEY_RIGHT", true, true, false},
	{"sonora.prev", "Previous song", "prev", NULL, "OBS_KEY_LEFT", true, true, false},
	{"sonora.genre", "Cycle genres", "genre_next", NULL, "OBS_KEY_G", true, true, false},
	{"sonora.random", "Random genre", "random", NULL, "OBS_KEY_R", true, true, false},
	{"sonora.fav", "Favourite this song", "fav", NULL, "OBS_KEY_F", true, true, false},
	{"sonora.mini", "Show / hide the mini widget", "mini", NULL, "OBS_KEY_M", true, true, false},
	{"sonora.mode.gaming", "Gaming mode", "option", "mode-gaming", "OBS_KEY_F6", false, false, false},
	{"sonora.mode.chill", "Chill mode", "option", "mode-chill", "OBS_KEY_F7", false, false, false},
	{"sonora.mode.horror", "Horror mode", "option", "mode-horror", "OBS_KEY_F8", false, false, false},
	{"sonora.mode.cinematic", "Cinematic mode", "option", "mode-cinematic", "OBS_KEY_F9", false, false, false},
	{"sonora.mode.fun", "Fun mode", "option", "mode-fun", NULL, false, false, false},
	{"sonora.genre_prev", "Previous genre", "genre_prev", NULL, NULL, false, false, false},
	{"sonora.similar", "Play a similar song", "similar", NULL, NULL, false, false, false},
	{"sonora.shuffle", "Shuffle on / off", "shuffle", NULL, NULL, false, false, false},
	{"sonora.overlay", "Show / hide the stream overlay", "overlay", NULL, NULL, false, false, false},
	{"sonora.vibe1", "Vibe 1 (first saved vibe)", "vibe_slot", "1", NULL, false, false, false},
	{"sonora.vibe2", "Vibe 2", "vibe_slot", "2", NULL, false, false, false},
	{"sonora.vibe3", "Vibe 3", "vibe_slot", "3", NULL, false, false, false},
	{"sonora.vibe4", "Vibe 4", "vibe_slot", "4", NULL, false, false, false},
	{"sonora.vibe5", "Vibe 5", "vibe_slot", "5", NULL, false, false, false},
	{"sonora.vibe6", "Vibe 6", "vibe_slot", "6", NULL, false, false, false},
};
#define HK_COUNT (sizeof(HK) / sizeof(HK[0]))

struct sonora;
struct hk_ctx {
	struct sonora *s;
	size_t idx;
};

struct sonora {
	obs_source_t *source;
	struct player *p;
	obs_hotkey_id hk[HK_COUNT];
	struct hk_ctx ctx[HK_COUNT];
	bool created; /* settings changes after this point come from the user */
	struct sonora *next;
};

/* ---------------------------------------------------------------- talk-over ducking */

/* An ordinary OBS compressor filter on the SONORA source, keyed (sidechain) by the microphone: when the mic picks
   up speech the music dips, and comes back when you stop. It's saved with the scene like any filter. */
#define DUCK_FILTER "SONORA ducking"

static void apply_ducking(struct sonora *s, obs_data_t *d)
{
	bool on = obs_data_get_bool(d, "duck");
	const char *mic = obs_data_get_string(d, "duck_mic");
	long long k = obs_data_get_int(d, "duck_strength");
	if (k < 0 || k > 2)
		k = 1;
	obs_source_t *f = obs_source_get_filter_by_name(s->source, DUCK_FILTER);
	if (!on || !mic || !*mic) {
		if (f)
			obs_source_filter_remove(s->source, f);
	} else {
		/* speech around -25 dB RMS: roughly 6, 10 or 15 dB quieter */
		static const double ratio[] = {3.0, 6.0, 12.0}, thr[] = {-35.0, -38.0, -42.0};
		obs_data_t *fs = obs_data_create();
		obs_data_set_double(fs, "ratio", ratio[k]);
		obs_data_set_double(fs, "threshold", thr[k]);
		obs_data_set_int(fs, "attack_time", 10);
		obs_data_set_int(fs, "release_time", 600);
		obs_data_set_double(fs, "output_gain", 0.0);
		obs_data_set_string(fs, "sidechain_source", mic);
		if (f) {
			obs_source_update(f, fs);
		} else {
			f = obs_source_create("compressor_filter", DUCK_FILTER, fs, NULL);
			if (f)
				obs_source_filter_add(s->source, f);
		}
		obs_data_release(fs);
		blog(LOG_INFO, "[SONORA] music lowers while \"%s\" picks up speech", mic);
	}
	if (f)
		obs_source_release(f);
}

struct mic_list {
	obs_property_t *p;
	char names[48][128];
	int n;
};

static void mic_add(struct mic_list *l, obs_source_t *src)
{
	if (!src || !(obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO))
		return;
	const char *id = obs_source_get_unversioned_id(src), *name = obs_source_get_name(src);
	if (!name || !*name || (id && !strcmp(id, "sonora_source")) || l->n >= 48)
		return;
	for (int i = 0; i < l->n; i++)
		if (!strcmp(l->names[i], name))
			return;
	snprintf(l->names[l->n++], sizeof l->names[0], "%s", name);
	obs_property_list_add_string(l->p, name, name);
}

static bool mic_enum(void *param, obs_source_t *src)
{
	mic_add(param, src);
	return true;
}

/* ---------------------------------------------------------------- module-wide state */

static SRWLOCK g_lock = SRWLOCK_INIT;
static struct sonora *g_list; /* newest first: the head is the one the dock/overlay/mini control */
static struct web *g_web;
static struct miniwin *g_mini;
static char *g_config_dir;

static void attach_primary_locked(void)
{
	struct player *p = g_list ? g_list->p : NULL;
	web_set_player(g_web, p);
	miniwin_set_player(g_mini, p);
}

void sonora_module_init(void)
{
	char *cfg = obs_module_config_path("");
	if (cfg) {
		os_mkdirs(cfg);
		size_t n = strlen(cfg);
		while (n && (cfg[n - 1] == '/' || cfg[n - 1] == '\\'))
			cfg[--n] = 0;
		g_config_dir = xstrdup(cfg);
		bfree(cfg);
	} else {
		g_config_dir = xstrdup(".");
	}
	char *web_dir = obs_module_file("web");
	char *err = NULL;
	g_web = web_start(web_dir ? web_dir : "web", g_config_dir, SONORA_PORT, &err);
	if (!g_web)
		blog(LOG_ERROR, "[SONORA] local server failed: %s", err ? err : "?");
	else
		blog(LOG_INFO, "[SONORA] dock and overlay at http://127.0.0.1:%d", web_port(g_web));
	free(err);
	bfree(web_dir);
	g_mini = miniwin_create(g_config_dir);
}

void sonora_module_shutdown(void)
{
	miniwin_destroy(g_mini);
	g_mini = NULL;
	web_stop(g_web);
	g_web = NULL;
	http_win_shutdown();
	free(g_config_dir);
	g_config_dir = NULL;
}

/* ---------------------------------------------------------------- helpers */

static void copy_to_clipboard(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (size_t)n * sizeof(wchar_t));
	if (!h)
		return;
	wchar_t *w = GlobalLock(h);
	MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
	GlobalUnlock(h);
	if (OpenClipboard(NULL)) {
		EmptyClipboard();
		if (!SetClipboardData(CF_UNICODETEXT, h))
			GlobalFree(h);
		CloseClipboard();
	} else {
		GlobalFree(h);
	}
}

static void audio_out(void *ud, const float *l, const float *r, uint32_t frames, uint32_t rate, uint64_t ts)
{
	struct sonora *s = ud;
	struct obs_source_audio a;
	memset(&a, 0, sizeof a);
	a.data[0] = (const uint8_t *)l;
	a.data[1] = (const uint8_t *)r;
	a.frames = frames;
	a.speakers = SPEAKERS_STEREO;
	a.format = AUDIO_FORMAT_FLOAT_PLANAR;
	a.samples_per_sec = rate;
	a.timestamp = ts;
	obs_source_output_audio(s->source, &a);
}

static void host_cmd(void *ud, const char *cmd)
{
	(void)ud;
	if (str_eq(cmd, "mini")) {
		AcquireSRWLockShared(&g_lock);
		miniwin_toggle(g_mini);
		ReleaseSRWLockShared(&g_lock);
	}
}

static void log_cb(int level, const char *msg)
{
	blog(level >= 2 ? LOG_WARNING : LOG_INFO, "%s", msg);
}

static uint64_t now_ns(void)
{
	return os_gettime_ns();
}

static void hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *key, bool pressed)
{
	(void)id, (void)key;
	struct hk_ctx *c = data;
	if (pressed)
		player_cmd(c->s->p, HK[c->idx].cmd, HK[c->idx].arg);
}

static void default_monitoring_task(void *param)
{
	obs_weak_source_t *w = param;
	obs_source_t *src = obs_weak_source_get_source(w);
	if (src) {
		/* so you hear the music in your headphones; change it in Advanced Audio Properties */
		obs_source_set_monitoring_type(src, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
		obs_source_release(src);
	}
	obs_weak_source_release(w);
}

/* ---------------------------------------------------------------- obs_source_info */

static const char *sonora_name(void *unused)
{
	(void)unused;
	return "SONORA (Epidemic Sound music)";
}

static void sonora_defaults(obs_data_t *d)
{
	obs_data_set_default_string(d, "client_id", "");
	obs_data_set_default_int(d, "skip_fade", 700);
	obs_data_set_default_int(d, "end_fade", 2500);
	obs_data_set_default_bool(d, "duck", false);
	obs_data_set_default_string(d, "duck_mic", "Mic/Aux");
	obs_data_set_default_int(d, "duck_strength", 1);
}

static void sonora_update(void *data, obs_data_t *d)
{
	struct sonora *s = data;
	player_set_client_id(s->p, obs_data_get_string(d, "client_id"));
	const char *key = obs_data_get_string(d, "api_key");
	if (key && *key) {
		/* keep the key encrypted in SONORA's own store, not in the scene collection file */
		player_set_api_key(s->p, key);
		obs_data_set_string(d, "api_key", "");
	}
	player_set_fades(s->p, (uint32_t)obs_data_get_int(d, "skip_fade"), (uint32_t)obs_data_get_int(d, "end_fade"));
	if (s->created) /* a scene's saved filters are restored by OBS itself */
		apply_ducking(s, d);
}

static void *sonora_create(obs_data_t *settings, obs_source_t *source)
{
	struct sonora *s = bzalloc(sizeof(*s));
	s->source = source;
	struct player_cfg cfg;
	memset(&cfg, 0, sizeof cfg);
	cfg.http = http_win_request;
	cfg.output = audio_out;
	cfg.output_ud = s;
	cfg.now_ns = now_ns;
	cfg.open_url = plat_open_url;
	cfg.host_cmd = host_cmd;
	cfg.config_dir = g_config_dir;
	cfg.log = log_cb;
	cfg.port = g_web ? web_port(g_web) : SONORA_PORT;
	s->p = player_create(&cfg);

	bool first_time = !obs_data_get_bool(settings, "sonora_defaults_v1");
	for (size_t i = 0; i < HK_COUNT; i++) {
		s->ctx[i].s = s;
		s->ctx[i].idx = i;
		s->hk[i] = obs_hotkey_register_source(source, HK[i].name, HK[i].desc, hotkey, &s->ctx[i]);
		if (first_time && HK[i].key && s->hk[i] != OBS_INVALID_HOTKEY_ID) {
			obs_data_array_t *arr = obs_data_array_create();
			obs_data_t *k = obs_data_create();
			obs_data_set_string(k, "key", HK[i].key);
			obs_data_set_bool(k, "control", HK[i].ctrl);
			obs_data_set_bool(k, "alt", HK[i].alt);
			obs_data_set_bool(k, "shift", HK[i].shift);
			obs_data_set_bool(k, "command", false);
			obs_data_array_push_back(arr, k);
			obs_hotkey_load(s->hk[i], arr);
			obs_data_release(k);
			obs_data_array_release(arr);
		}
	}
	if (first_time) {
		obs_data_set_bool(settings, "sonora_defaults_v1", true);
		obs_queue_task(OBS_TASK_UI, default_monitoring_task, obs_source_get_weak_source(source), false);
	}
	sonora_update(s, settings);
	s->created = true;

	AcquireSRWLockExclusive(&g_lock);
	s->next = g_list;
	g_list = s;
	attach_primary_locked();
	ReleaseSRWLockExclusive(&g_lock);
	return s;
}

static void sonora_destroy(void *data)
{
	struct sonora *s = data;
	AcquireSRWLockExclusive(&g_lock);
	for (struct sonora **pp = &g_list; *pp; pp = &(*pp)->next)
		if (*pp == s) {
			*pp = s->next;
			break;
		}
	attach_primary_locked(); /* detach this player from the dock/overlay/mini before freeing it */
	ReleaseSRWLockExclusive(&g_lock);
	player_destroy(s->p);
	bfree(s);
}

/* ---------------------------------------------------------------- properties */

static bool btn_cmd(obs_properties_t *props, obs_property_t *prop, void *data, const char *cmd)
{
	(void)props, (void)prop;
	struct sonora *s = data;
	player_cmd(s->p, cmd, NULL);
	return false;
}
static bool b_signin(obs_properties_t *a, obs_property_t *b, void *d) { return btn_cmd(a, b, d, "login"); }
static bool b_signout(obs_properties_t *a, obs_property_t *b, void *d) { return btn_cmd(a, b, d, "logout"); }
static bool b_toggle(obs_properties_t *a, obs_property_t *b, void *d) { return btn_cmd(a, b, d, "toggle"); }
static bool b_next(obs_properties_t *a, obs_property_t *b, void *d) { return btn_cmd(a, b, d, "next"); }
static bool b_prev(obs_properties_t *a, obs_property_t *b, void *d) { return btn_cmd(a, b, d, "prev"); }
static bool b_mini(obs_properties_t *a, obs_property_t *b, void *d) { return btn_cmd(a, b, d, "mini"); }

static bool b_copy_dock(obs_properties_t *a, obs_property_t *b, void *d)
{
	(void)a, (void)b, (void)d;
	char *u = web_dock_url(g_web);
	copy_to_clipboard(u);
	free(u);
	return false;
}

static bool b_copy_overlay(obs_properties_t *a, obs_property_t *b, void *d)
{
	(void)a, (void)b, (void)d;
	char *u = web_overlay_url(g_web);
	copy_to_clipboard(u);
	free(u);
	return false;
}

struct add_ctx {
	const char *sonora_name;
	obs_source_t *overlay;
	int added;
};

static bool add_to_scene(void *param, obs_source_t *scene_src)
{
	struct add_ctx *c = param;
	obs_scene_t *scene = obs_scene_from_source(scene_src);
	if (!scene || !obs_scene_find_source(scene, c->sonora_name))
		return true;
	if (obs_scene_find_source(scene, obs_source_get_name(c->overlay)))
		return true;
	obs_sceneitem_t *it = obs_scene_add(scene, c->overlay);
	if (it) {
		struct vec2 pos;
		pos.x = 24.f;
		pos.y = 24.f;
		obs_sceneitem_set_pos(it, &pos);
		c->added++;
	}
	return true;
}

static bool b_add_overlay(obs_properties_t *a, obs_property_t *b, void *data)
{
	(void)a, (void)b;
	struct sonora *s = data;
	char *url = web_overlay_url(g_web);
	obs_source_t *ov = obs_get_source_by_name("SONORA Overlay");
	obs_data_t *st = obs_data_create();
	obs_data_set_string(st, "url", url);
	obs_data_set_bool(st, "is_local_file", false);
	obs_data_set_int(st, "width", 640);
	obs_data_set_int(st, "height", 160);
	obs_data_set_int(st, "fps", 60);
	obs_data_set_bool(st, "fps_custom", true);
	obs_data_set_bool(st, "shutdown", false);
	obs_data_set_bool(st, "restart_when_active", false);
	if (ov)
		obs_source_update(ov, st);
	else
		ov = obs_source_create("browser_source", "SONORA Overlay", st, NULL);
	obs_data_release(st);
	free(url);
	if (!ov)
		return false;
	struct add_ctx c = {obs_source_get_name(s->source), ov, 0};
	obs_enum_scenes(add_to_scene, &c);
	blog(LOG_INFO, "[SONORA] overlay added to %d scene(s)", c.added);
	obs_source_release(ov);
	return false;
}

static obs_properties_t *sonora_props(void *data)
{
	struct sonora *s = data;
	obs_properties_t *props = obs_properties_create();
	struct player_view v;
	player_view(s->p, &v);
	char line[512];
	int port = g_web ? web_port(g_web) : SONORA_PORT;

	/* account */
	obs_properties_t *acc = obs_properties_create();
	struct sbuf st = {0};
	player_state_json(s->p, &st);
	bool connect = strstr(st.s, "\"account\":\"connect\"") != NULL, apikey = strstr(st.s, "\"account\":\"apikey\"") != NULL;
	bool mcp = strstr(st.s, "\"service\":\"mcp\"") != NULL, partner = strstr(st.s, "\"service\":\"api\"") != NULL;
	sb_free(&st);
	snprintf(line, sizeof line, "%s%s%s",
		 connect   ? "✔ Signed in with your Epidemic Sound account."
		 : mcp     ? "✔ Connected with your Epidemic Sound API key."
		 : partner ? "✔ Using a developer API key (partner API)."
		 : apikey  ? "Checking your Epidemic Sound API key..."
			   : "Not connected yet. Paste your Epidemic Sound API key below.",
		 v.message[0] ? "  " : "", v.message);
	obs_properties_add_text(acc, "acc_status", line, OBS_TEXT_INFO);
	obs_property_t *k = obs_properties_add_text(acc, "api_key",
						    player_has_api_key(s->p) ? "Epidemic Sound API key (saved, type to replace)"
									     : "Epidemic Sound API key",
						    OBS_TEXT_PASSWORD);
	obs_property_set_long_description(
		k, "Make one at epidemicsound.com > Account > API keys (works with a Pro or Creator subscription). "
		   "A developer-portal key works too. Stored encrypted for your Windows user, never in OBS's files.");
	obs_properties_add_text(acc, "acc_dev",
				"Developers only: sign in through your own Epidemic Sound partner app instead.", OBS_TEXT_INFO);
	obs_property_t *cid = obs_properties_add_text(acc, "client_id", "Client ID", OBS_TEXT_DEFAULT);
	snprintf(line, sizeof line,
		 "From developers.epidemicsound.com: create an app with this redirect URI: http://127.0.0.1:%d/callback",
		 port);
	obs_property_set_long_description(cid, line);
	snprintf(line, sizeof line, "Redirect URI for your app: http://127.0.0.1:%d/callback", port);
	obs_properties_add_text(acc, "acc_redirect", line, OBS_TEXT_INFO);
	obs_properties_add_button2(acc, "signin", "Sign in with Epidemic Sound", b_signin, s);
	obs_properties_add_button2(acc, "signout", "Sign out", b_signout, s);
	obs_properties_add_group(props, "account", "Epidemic Sound account", OBS_GROUP_NORMAL, acc);

	/* playback */
	obs_properties_t *pb = obs_properties_create();
	if (v.has_track)
		snprintf(line, sizeof line, "Now playing: %s by %s  (%s)", v.title, v.artists, v.station);
	else
		snprintf(line, sizeof line, "Station: %s", v.station);
	obs_properties_add_text(pb, "pb_now", line, OBS_TEXT_INFO);
	obs_properties_add_button2(pb, "toggle", "Play / Pause", b_toggle, s);
	obs_properties_add_button2(pb, "prev", "Previous song", b_prev, s);
	obs_properties_add_button2(pb, "next", "Next song", b_next, s);
	obs_properties_add_button2(pb, "mini", "Show / hide the mini widget", b_mini, s);
	obs_properties_add_int_slider(pb, "skip_fade", "Crossfade when switching (ms)", 100, 3000, 50);
	obs_properties_add_int_slider(pb, "end_fade", "Crossfade between songs (ms)", 200, 8000, 100);
	obs_properties_add_group(props, "playback", "Playback", OBS_GROUP_NORMAL, pb);

	/* talking over the music */
	obs_properties_t *tk = obs_properties_create();
	obs_properties_add_text(tk, "duck_help",
				"While you speak, the music dips so viewers hear you clearly, then comes back up.", OBS_TEXT_INFO);
	obs_properties_add_bool(tk, "duck", "Lower the music while I talk");
	struct mic_list *ml = bzalloc(sizeof(*ml));
	ml->p = obs_properties_add_list(tk, "duck_mic", "Microphone", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	for (int ch = 1; ch <= 6; ch++) { /* Settings → Audio devices (Desktop Audio, Mic/Aux, ...) */
		obs_source_t *g = obs_get_output_source((uint32_t)ch);
		mic_add(ml, g);
		if (g)
			obs_source_release(g);
	}
	obs_enum_sources(mic_enum, ml);
	bfree(ml);
	obs_property_t *str = obs_properties_add_list(tk, "duck_strength", "How much quieter", OBS_COMBO_TYPE_LIST,
						      OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(str, "A little (about 6 dB)", 0);
	obs_property_list_add_int(str, "Clearly (about 10 dB)", 1);
	obs_property_list_add_int(str, "A lot (about 15 dB)", 2);
	obs_properties_add_group(props, "talk", "Talking over the music", OBS_GROUP_NORMAL, tk);

	/* dock & overlay */
	obs_properties_t *ui = obs_properties_create();
	obs_properties_add_text(ui, "ui_help",
				"Dock: View → Docks → Custom Browser Docks → paste the dock URL. Overlay: one click below, or "
				"add a Browser Source (640×160) with the overlay URL.",
				OBS_TEXT_INFO);
	obs_properties_add_button2(ui, "copy_dock", "Copy dock URL", b_copy_dock, s);
	obs_properties_add_button2(ui, "copy_overlay", "Copy overlay URL", b_copy_overlay, s);
	obs_properties_add_button2(ui, "add_overlay", "Add the now-playing overlay to scenes with SONORA", b_add_overlay, s);
	obs_properties_add_text(ui, "ui_hotkeys",
				"Hotkeys: Settings → Hotkeys → SONORA (defaults: Ctrl+Alt+Space/→/←/G/R/F/M, F6–F9 modes; Vibe 1–6 "
				"play your saved vibes, set keys for them there).",
				OBS_TEXT_INFO);
	obs_properties_add_group(props, "ui", "Dock, overlay and hotkeys", OBS_GROUP_NORMAL, ui);
	return props;
}

struct obs_source_info sonora_source_info = {
	.id = "sonora_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE,
	.icon_type = OBS_ICON_TYPE_AUDIO_OUTPUT,
	.get_name = sonora_name,
	.create = sonora_create,
	.destroy = sonora_destroy,
	.update = sonora_update,
	.get_defaults = sonora_defaults,
	.get_properties = sonora_props,
};
