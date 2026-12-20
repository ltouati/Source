/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 * All rights reserved.
 *
 * Hybrid Multi-GPU (PRIME Offload) & Battery-Aware dGPU Policy helper shared
 * across gpu_microvm, venus_guestd, venus-gpu CLI, and Deskbar PowerStatus.
 */
#ifndef _RENKU_VENUS_HYBRID_POLICY_H_
#define _RENKU_VENUS_HYBRID_POLICY_H_

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VENUS_DGPU_CONF_DIR	"/boot/system/settings/venus"
#define VENUS_DGPU_CONF_PATH	"/boot/system/settings/venus/dgpu.conf"
#define VENUS_DGPU_STATE_PATH	"/var/run/venus/dgpu"
#define VENUS_ACPI_AC_PATH	"/dev/power/acpi_ac/0"

enum venus_dgpu_policy {
	VENUS_DGPU_POLICY_AUTO		= 0,	/* AC only (default) */
	VENUS_DGPU_POLICY_ALWAYS_ON	= 1,	/* Always activate dGPU */
	VENUS_DGPU_POLICY_IGPU_ONLY	= 2,	/* Keep dGPU suspended (D3cold) */
};

enum venus_gpu_policy_action {
	VENUS_GPU_POLICY_ACTION_QUERY	= 0,
	VENUS_GPU_POLICY_ACTION_SET	= 1,
};

static inline bool
venus_dgpu_policy_valid(uint32_t policy)
{
	return policy <= VENUS_DGPU_POLICY_IGPU_ONLY;
}


static inline const char *
venus_dgpu_policy_name(enum venus_dgpu_policy policy)
{
	switch (policy) {
		case VENUS_DGPU_POLICY_AUTO:
			return "auto";
		case VENUS_DGPU_POLICY_ALWAYS_ON:
			return "on";
		case VENUS_DGPU_POLICY_IGPU_ONLY:
			return "off";
		default:
			return "auto";
	}
}


static inline bool
venus_dgpu_policy_parse(const char *str, enum venus_dgpu_policy *out)
{
	if (str == NULL || out == NULL)
		return false;
	if (strcmp(str, "auto") == 0 || strcmp(str, "ac") == 0
		|| strcmp(str, "ac_only") == 0) {
		*out = VENUS_DGPU_POLICY_AUTO;
		return true;
	}
	if (strcmp(str, "on") == 0 || strcmp(str, "always") == 0
		|| strcmp(str, "always_on") == 0 || strcmp(str, "dgpu") == 0) {
		*out = VENUS_DGPU_POLICY_ALWAYS_ON;
		return true;
	}
	if (strcmp(str, "off") == 0 || strcmp(str, "igpu") == 0
		|| strcmp(str, "igpu_only") == 0) {
		*out = VENUS_DGPU_POLICY_IGPU_ONLY;
		return true;
	}
	return false;
}


/*
 * Core battery-aware policy decision:
 *   - No dGPU present -> false
 *   - iGPU Only       -> false
 *   - Always On       -> true
 *   - Auto (AC only)  -> on_ac
 */
static inline bool
venus_dgpu_should_enable(enum venus_dgpu_policy policy, bool on_ac,
	bool has_dgpu)
{
	if (!has_dgpu)
		return false;
	switch (policy) {
		case VENUS_DGPU_POLICY_ALWAYS_ON:
			return true;
		case VENUS_DGPU_POLICY_IGPU_ONLY:
			return false;
		case VENUS_DGPU_POLICY_AUTO:
		default:
			return on_ac;
	}
}


/*
 * Read persisted dGPU policy from path (symlink-safe, bounded).
 * Absent or malformed settings fail safe to VENUS_DGPU_POLICY_AUTO (AC only).
 */
static inline enum venus_dgpu_policy
venus_dgpu_read_policy_file(const char *path)
{
	if (path == NULL || path[0] == '\0')
		path = VENUS_DGPU_CONF_PATH;

	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return VENUS_DGPU_POLICY_AUTO;

	struct stat st;
	char buf[256];
	ssize_t n = -1;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0
		&& st.st_size < (off_t)sizeof(buf)) {
		n = read(fd, buf, sizeof(buf) - 1);
	}
	close(fd);
	if (n <= 0)
		return VENUS_DGPU_POLICY_AUTO;
	buf[n] = '\0';

	enum venus_dgpu_policy result = VENUS_DGPU_POLICY_AUTO;
	char *cursor = buf;
	while (*cursor != '\0') {
		char *line = cursor;
		char *nl = strchr(cursor, '\n');
		if (nl != NULL) {
			*nl = '\0';
			cursor = nl + 1;
		} else {
			cursor += strlen(cursor);
		}
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' '
			|| line[len - 1] == '\t')) {
			line[--len] = '\0';
		}
		if (strncmp(line, "MODE=", 5) == 0) {
			enum venus_dgpu_policy parsed;
			if (venus_dgpu_policy_parse(line + 5, &parsed))
				result = parsed;
		}
	}
	return result;
}


/*
 * Portable negative-error helper: Haiku defines POSIX errno constants as
 * negative status_t values (including ENOMEM == INT32_MIN), whereas Linux
 * defines them positive. Always return a negative error without -INT32_MIN UB.
 */
static inline int
venus_policy_errno_neg(int err)
{
	if (err == 0)
		return (EIO < 0) ? EIO : -EIO;
	return (err < 0) ? err : -err;
}


static inline const char *
venus_policy_strerror(int err)
{
	int code = (EINVAL < 0) ? err : -err;
	return strerror(code);
}


static inline int
venus_policy_write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		errno = 0;
		ssize_t wn = write(fd, buf + off, len - off);
		if (wn < 0) {
			if (errno == EINTR)
				continue;
			return venus_policy_errno_neg(errno);
		}
		if (wn == 0)
			return venus_policy_errno_neg(EIO);
		off += (size_t)wn;
	}
	return 0;
}


static inline void
venus_policy_sanitize_str(const char *src, char *dst, size_t cap)
{
	if (dst == NULL || cap == 0)
		return;
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t i = 0;
	for (; i + 1 < cap && src[i] != '\0'; i++) {
		unsigned char c = (unsigned char)src[i];
		dst[i] = (c >= 0x20U && c < 0x7fU) ? (char)c : ' ';
	}
	dst[i] = '\0';
}


/*
 * Atomically persist dGPU policy to path (creates parent directory if needed).
 */
static inline int
venus_dgpu_write_policy_file(const char *path, enum venus_dgpu_policy policy)
{
	if (!venus_dgpu_policy_valid((uint32_t)policy))
		return venus_policy_errno_neg(EINVAL);
	if (path == NULL || path[0] == '\0')
		path = VENUS_DGPU_CONF_PATH;

	const char *slash = strrchr(path, '/');
	if (slash != NULL && slash > path) {
		char dir[512];
		size_t dlen = (size_t)(slash - path);
		if (dlen >= sizeof(dir))
			return venus_policy_errno_neg(ENAMETOOLONG);
		memcpy(dir, path, dlen);
		dir[dlen] = '\0';
		(void)mkdir(dir, 0755);
	}

	char tmp[544];
	int tlen = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
	if (tlen <= 0 || (size_t)tlen >= sizeof(tmp))
		return venus_policy_errno_neg(ENAMETOOLONG);

	int fd = mkstemp(tmp);
	if (fd < 0)
		return venus_policy_errno_neg(errno);
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	(void)fchmod(fd, 0644);

	char content[128];
	int clen = snprintf(content, sizeof(content),
		"# RenkuOS Reverse Venus hybrid dGPU policy (auto|on|off)\n"
		"MODE=%s\n", venus_dgpu_policy_name(policy));
	if (clen <= 0 || (size_t)clen >= sizeof(content)) {
		close(fd);
		(void)unlink(tmp);
		return venus_policy_errno_neg(EINVAL);
	}
	int werr = venus_policy_write_all(fd, content, (size_t)clen);
	if (close(fd) != 0 && werr == 0)
		werr = venus_policy_errno_neg(errno);
	if (werr != 0) {
		(void)unlink(tmp);
		return werr;
	}
	if (rename(tmp, path) != 0) {
		int rerr = venus_policy_errno_neg(errno);
		(void)unlink(tmp);
		return rerr;
	}
	return 0;
}


/*
 * Query host ACPI AC-adapter status from dev_path (default /dev/power/acpi_ac/0).
 * Returns true if on AC power or if no ACPI AC device exists (desktop/workstation).
 */
static inline bool
venus_host_query_ac_online_at(const char *dev_path)
{
	if (dev_path == NULL || dev_path[0] == '\0')
		dev_path = VENUS_ACPI_AC_PATH;

	int fd = open(dev_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		/* No ACPI AC adapter (desktop / VM without battery): assume AC. */
		return true;
	}
	uint8_t status = 1;
	ssize_t n = read(fd, &status, sizeof(status));
	close(fd);
	if (n != (ssize_t)sizeof(status))
		return true;
	return status != 0;
}


static inline bool
venus_host_query_ac_online(void)
{
	return venus_host_query_ac_online_at(VENUS_ACPI_AC_PATH);
}


/*
 * Publish or remove live hybrid dGPU presence state for UI consumers
 * (e.g. Deskbar PowerStatus hides the Discrete GPU menu when no dGPU exists).
 */
static inline int
venus_dgpu_write_state_file(const char *path, bool has_dgpu, bool dgpu_active,
	const char *igpu_name, const char *dgpu_name)
{
	if (path == NULL || path[0] == '\0')
		path = VENUS_DGPU_STATE_PATH;

	if (!has_dgpu) {
		struct stat st;
		if (lstat(path, &st) == 0 && S_ISREG(st.st_mode)
			&& st.st_uid == geteuid()) {
			(void)unlink(path);
		}
		return 0;
	}

	const char *slash = strrchr(path, '/');
	if (slash != NULL && slash > path) {
		char dir[512];
		size_t dlen = (size_t)(slash - path);
		if (dlen >= sizeof(dir))
			return venus_policy_errno_neg(ENAMETOOLONG);
		memcpy(dir, path, dlen);
		dir[dlen] = '\0';
		(void)mkdir(dir, 0755);
	}

	char tmp[544];
	int tlen = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
	if (tlen <= 0 || (size_t)tlen >= sizeof(tmp))
		return venus_policy_errno_neg(ENAMETOOLONG);

	int fd = mkstemp(tmp);
	if (fd < 0)
		return venus_policy_errno_neg(errno);
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	(void)fchmod(fd, 0644);

	char safe_igpu[64];
	char safe_dgpu[64];
	venus_policy_sanitize_str(igpu_name, safe_igpu, sizeof(safe_igpu));
	venus_policy_sanitize_str(dgpu_name, safe_dgpu, sizeof(safe_dgpu));

	char content[256];
	int clen = snprintf(content, sizeof(content),
		"HAS_DGPU=1\nACTIVE=%u\nIGPU=%s\nDGPU=%s\n",
		dgpu_active ? 1U : 0U, safe_igpu, safe_dgpu);
	if (clen <= 0 || (size_t)clen >= sizeof(content)) {
		close(fd);
		(void)unlink(tmp);
		return venus_policy_errno_neg(EINVAL);
	}
	int werr = venus_policy_write_all(fd, content, (size_t)clen);
	if (close(fd) != 0 && werr == 0)
		werr = venus_policy_errno_neg(errno);
	if (werr != 0) {
		(void)unlink(tmp);
		return werr;
	}
	if (rename(tmp, path) != 0) {
		int rerr = venus_policy_errno_neg(errno);
		(void)unlink(tmp);
		return rerr;
	}
	return 0;
}


/*
 * Check whether the live GPU microVM reported a physical discrete GPU.
 * Symlink-safe, bounded, non-blocking; returns false if absent or untrusted.
 */
static inline bool
venus_dgpu_is_present_at(const char *path)
{
	if (path == NULL || path[0] == '\0')
		path = VENUS_DGPU_STATE_PATH;

	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return false;

	struct stat st;
	char buf[512];
	ssize_t n = -1;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)
		&& (st.st_uid == 0 || st.st_uid == geteuid())
		&& st.st_size > 0 && st.st_size < (off_t)sizeof(buf)) {
		n = read(fd, buf, sizeof(buf) - 1);
	}
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';

	char *cursor = buf;
	while (*cursor != '\0') {
		char *line = cursor;
		char *nl = strchr(cursor, '\n');
		if (nl != NULL) {
			*nl = '\0';
			cursor = nl + 1;
		} else {
			cursor += strlen(cursor);
		}
		if (strcmp(line, "HAS_DGPU=1") == 0)
			return true;
	}
	return false;
}


static inline bool
venus_dgpu_is_present(void)
{
	return venus_dgpu_is_present_at(VENUS_DGPU_STATE_PATH);
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_HYBRID_POLICY_H_ */
