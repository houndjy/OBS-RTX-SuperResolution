/*
SPDX-License-Identifier: GPL-2.0-or-later
OBS RTX Super Resolution v2.x
Plugin support and logging helpers (pre-configured for direct/non-CMake builds).
*/

#include "plugin-support.h"

const char *PLUGIN_NAME = "rtx-superresolution";
const char *PLUGIN_VERSION = "2.5.1";

void obs_log(int log_level, const char *format, ...)
{
	if (!format)
		return;

	size_t length = 4 + strlen(PLUGIN_NAME) + strlen(format);
	char *tmpl = (char *)malloc(length + 1);
	if (!tmpl)
		return;

	snprintf(tmpl, length + 1, "[%s] %s", PLUGIN_NAME, format);

	va_list args;
	va_start(args, format);
	blogva(log_level, tmpl, args);
	va_end(args);

	free(tmpl);
}
