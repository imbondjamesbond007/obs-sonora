/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <obs-module.h>
#include "version.h"

extern struct obs_source_info sonora_source_info;
void sonora_module_init(void);
void sonora_module_shutdown(void);
