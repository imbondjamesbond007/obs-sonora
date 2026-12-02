/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sonora.h"
#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-sonora", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "SONORA: Epidemic Sound music for your stream, with hotkeys, a dock, an overlay and a mini widget";
}

bool obs_module_load(void)
{
	sonora_module_init();
	obs_register_source(&sonora_source_info);
	blog(LOG_INFO, "[SONORA] loaded version %s", SONORA_VERSION);
	return true;
}

void obs_module_unload(void)
{
	sonora_module_shutdown();
}
