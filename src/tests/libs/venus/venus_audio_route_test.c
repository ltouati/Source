/*
 * SPDX-License-Identifier: MIT
 * Copyright 2026, RenkuOS Contributors.
 *
 * Linux host test for the guest ALSA discovery path:
 * make -C src/tools/venus_guestd check
 */

#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <sound/asound.h>

#include <graphics/venus/venus_kms_wire.h>
#include <graphics/venus/venus_ring.h>


struct guest_audio_state;
struct guestd_state {
	struct guest_audio_state *audio;
	bool loopback;
	uint32_t active_ch;
};

static const char *const kNodes[] = {
	"pcmC0D10p", "pcmC0D8p", "pcmC1D0p", "pcmC0D9p", "pcmC0D3c",
	"pcmC0D7p", "pcmC0D3p", "pcmC0D2", "controlC0", "pcmC0D2p-extra",
};
static size_t sIndex;
static bool sReverse;
static uint32_t sConnected;


static DIR *
mock_opendir(const char *path)
{
	assert(strcmp(path, "/dev/snd") == 0);
	sIndex = 0;
	return (DIR *)&sIndex;
}


static struct dirent *
mock_readdir(DIR *dir)
{
	assert(dir == (DIR *)&sIndex);
	static struct dirent entry;
	size_t count = sizeof(kNodes) / sizeof(kNodes[0]);
	if (sIndex == count)
		return NULL;
	strcpy(entry.d_name, kNodes[sReverse ? count - 1 - sIndex : sIndex]);
	sIndex++;
	return &entry;
}


static int
mock_closedir(DIR *dir)
{
	assert(dir == (DIR *)&sIndex);
	return 0;
}


static int
mock_open(const char *path, int flags, ...)
{
	assert((flags & O_ACCMODE) == O_RDONLY);
	if (strcmp(path, "/dev/snd/controlC0") == 0)
		return 10;
	assert(strcmp(path, "/dev/snd/controlC1") == 0);
	return 11;
}


static int
mock_close(int fd)
{
	assert(fd == 10 || fd == 11);
	return 0;
}


static int
mock_ioctl(int fd, unsigned long op, ...)
{
	assert(op == SNDRV_CTL_IOCTL_ELEM_INFO);
	va_list args;
	va_start(args, op);
	struct snd_ctl_elem_info *info = va_arg(args, struct snd_ctl_elem_info *);
	va_end(args);
	assert(info->id.iface == SNDRV_CTL_ELEM_IFACE_PCM);
	assert(strcmp((const char *)info->id.name, "ELD") == 0);
	if (fd == 11) {
		// An analog device has no PCM ELD control.
		assert(info->id.device == 0);
		errno = ENOENT;
		return -1;
	}
	assert(fd == 10);
	assert(info->id.device == 3 || info->id.device == 7 || info->id.device == 8
		|| info->id.device == 9 || info->id.device == 10);
	info->type = SNDRV_CTL_ELEM_TYPE_BYTES;
	info->count = info->id.device == sConnected ? 24 : 0;
	return 0;
}


static void
send_generic_reply(struct guestd_state *state, const struct venus_msg_header *request,
	int status)
{
	(void)state;
	(void)request;
	(void)status;
	abort();
}


static void
guestd_push_g2h(struct guestd_state *state, const struct venus_msg_header *header,
	const void *payload, uint32_t payload_size)
{
	(void)state;
	(void)header;
	(void)payload;
	(void)payload_size;
	abort();
}


#define opendir mock_opendir
#define readdir mock_readdir
#define closedir mock_closedir
#define open mock_open
#define close mock_close
#define ioctl mock_ioctl
#include "../../../tools/venus_guestd/venus_guestd_audio.h"
#undef ioctl
#undef close
#undef open
#undef closedir
#undef readdir
#undef opendir


static void
check_outputs(const struct guest_audio_state *audio)
{
	static const uint32_t ids[] = { 3, 7, 8, 9 };
	assert(audio->hw_audio_active);
	assert(audio->device_count == sizeof(ids) / sizeof(ids[0]));
	for (uint32_t i = 0; i < audio->device_count; i++) {
		const struct venus_audio_device_info *device = &audio->devices[i];
		assert(device->alsa_card == 0);
		assert(device->alsa_device == ids[i]);
		assert(device->device_id == ids[i]);
		assert(device->connected == (ids[i] == sConnected));
	}
}


int
main(void)
{
	struct guestd_state guest = {0};
	guestd_audio_probe(&guest);
	check_outputs(guest.audio);

	// Reordered enumeration and plug/unplug must not renumber outputs.
	sReverse = true;
	sConnected = 7;
	guest.audio->stream_open = true;
	guestd_audio_probe(&guest);
	check_outputs(guest.audio);
	sConnected = 3;
	guestd_audio_probe(&guest);
	check_outputs(guest.audio);
	sConnected = 0;
	guestd_audio_probe(&guest);
	check_outputs(guest.audio);

	guestd_audio_shutdown(&guest);
	puts("PASS: per-PCM ELD, HDMI-only outputs, stable IDs and hotplug");
	return 0;
}
