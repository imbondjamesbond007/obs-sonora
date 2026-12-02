/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SONORA's floating mini widget: a small always-on-top window (Windows only). */
#pragma once
#include "player.h"
#include <stdbool.h>

struct miniwin;

struct miniwin *miniwin_create(const char *config_dir);
void miniwin_destroy(struct miniwin *w);
void miniwin_set_player(struct miniwin *w, struct player *p); /* NULL detaches */
void miniwin_toggle(struct miniwin *w);
void miniwin_show(struct miniwin *w, bool show);
bool miniwin_visible(struct miniwin *w);

/* for tests: the window handle, and saving the next frame as a PNG (only while visible) */
void *miniwin_hwnd(struct miniwin *w);
#include <wchar.h>
bool miniwin_snapshot(struct miniwin *w, const wchar_t *png_path);
