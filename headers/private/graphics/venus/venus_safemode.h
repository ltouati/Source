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
#include <drivers/safemode_settings.h>
#include <errno.h>
#include <fcntl.h>
#include <safemode_defs.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>

static inline bool
venus_disabled_by_driver_settings(void)
{
	const char* path = "/boot/system/settings/kernel/drivers/venus";
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
	if (fd < 0) {
		if (errno == ENOENT)
			return false;
		syslog(LOG_WARNING, "venus: cannot open recovery settings: %s; disabling GPU microVM",
			path);
		return true;
	}

	struct stat info;
	void* settings = NULL;
	if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode))
		settings = load_driver_settings_file(fd);
	close(fd);
	if (settings == NULL) {
		syslog(LOG_WARNING, "venus: invalid recovery settings: %s; disabling GPU microVM",
			path);
		return true;
	}

	// Absent is the default; a present but invalid boolean opts out.
	bool disabled = get_driver_parameter(settings,
		B_SAFEMODE_DISABLE_GPU_MICROVM, NULL, "true") != NULL
		&& get_driver_boolean_parameter(settings, B_SAFEMODE_DISABLE_GPU_MICROVM, true, true);
	unload_driver_settings(settings);
	return disabled;
}
#endif

static inline bool
venus_disabled_by_safe_mode(void)
{
#ifdef __HAIKU__
	if (__get_safemode_boolean(B_SAFEMODE_SAFE_MODE, false)
		|| __get_safemode_boolean(B_SAFEMODE_FAIL_SAFE_VIDEO_MODE, false)
		|| __get_safemode_boolean(B_SAFEMODE_DISABLE_GPU_MICROVM, false)
		|| venus_disabled_by_driver_settings()) {
		return true;
	}
#endif

	// An environment setting can opt out, never override the boot flags.
	const char* env = getenv("RENKU_DISABLE_GPU_MICROVM");
	return env != NULL && env[0] != '\0' && strcmp(env, "0") != 0;
}

#endif /* _RENKU_VENUS_SAFEMODE_H_ */
