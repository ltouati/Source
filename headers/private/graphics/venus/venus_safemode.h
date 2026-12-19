/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */
#ifndef _RENKU_VENUS_SAFEMODE_H_
#define _RENKU_VENUS_SAFEMODE_H_

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifdef __HAIKU__
#include <driver_settings.h>
#include <safemode_defs.h>
#include <strings.h>
#include <syscalls.h>

static inline bool
venus_safe_mode_flag(const char* name)
{
	char value[16] = {0};
	size_t size = sizeof(value);
	if (_kern_get_safemode_option(name, value, &size) != B_OK)
		return false;
	value[sizeof(value) - 1] = '\0';
	return strcasecmp(value, "true") == 0 || strcasecmp(value, "on") == 0
		|| strcmp(value, "1") == 0 || strcasecmp(value, "yes") == 0
		|| strcasecmp(value, "enabled") == 0;
}
#endif


static inline bool
venus_disabled_by_safe_mode(void)
{
#ifdef __HAIKU__
	if (venus_safe_mode_flag(B_SAFEMODE_SAFE_MODE)
		|| venus_safe_mode_flag(B_SAFEMODE_FAIL_SAFE_VIDEO_MODE)
		|| venus_safe_mode_flag(B_SAFEMODE_DISABLE_GPU_MICROVM)) {
		return true;
	}

	void* settings = load_driver_settings("/boot/system/settings/kernel/drivers/venus");
	if (settings != NULL) {
		bool disabled = get_driver_boolean_parameter(settings,
			B_SAFEMODE_DISABLE_GPU_MICROVM, false, true);
		unload_driver_settings(settings);
		if (disabled)
			return true;
	}
#endif

	// An environment setting can opt out, never override the boot flags.
	const char* env = getenv("RENKU_DISABLE_GPU_MICROVM");
	return env != NULL && env[0] != '\0' && strcmp(env, "0") != 0;
}

#endif /* _RENKU_VENUS_SAFEMODE_H_ */
