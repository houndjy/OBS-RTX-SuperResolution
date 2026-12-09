/*
obs-rtx-superresolution v2.0
Copyright (C) 2023 Ben Jolley
Copyright (C) 2026 Contributors (v2.0 Native D3D11 VSR / TrueHDR & OBS 33 Modernization)

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include <obs-properties.h>
#include <obs-module.h>
#include "plugin-support.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("rtx-superresolution", "en-US")

extern bool load_nv_superresolution_filter(void);

const char *obs_module_name(void)
{
	return "OBS Super Resolution (RTX / GTX / Apple Silicon)";
}

const char *obs_module_description(void)
{
	return "Super Resolution filter for Windows NVIDIA RTX/GTX (FSRCNNX 16ch/8ch CNN, Maxine AI, Native D3D11 VSR+TrueHDR, Edge-Adaptive+RCAS) and macOS Apple Silicon (MetalFX + FSRCNNX)";
}

bool obs_module_load(void)
{
	bool loaded = load_nv_superresolution_filter();

	if (loaded)
		obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	else
		obs_log(LOG_WARNING,
			"no supported NVIDIA upscaling backend found (requires NVIDIA RTX GPU; Maxine VFX SDK optional) (version %s)",
			PLUGIN_VERSION);

	return loaded;
}

void obs_module_unload(void)
{
	obs_log(LOG_INFO, "plugin unloaded");
}
