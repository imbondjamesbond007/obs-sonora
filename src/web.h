/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SONORA's local web endpoints (dock, overlay, state stream, commands, sign-in redirect). */
#pragma once
#include "player.h"

struct web;

/* web_dir: folder with dock.html / overlay.html; config_dir: where the access key is kept. */
struct web *web_start(const char *web_dir, const char *config_dir, int port, char **err);
void web_stop(struct web *w);
/* The player the endpoints control (NULL while none exists). Safe against concurrent requests. */
void web_set_player(struct web *w, struct player *p);
int web_port(struct web *w);
/* URLs for OBS: dock (with access key) and overlay. malloc'd. */
char *web_dock_url(struct web *w);
char *web_overlay_url(struct web *w);
