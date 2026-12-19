/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Kernel-direct Linux ALSA HDMI / DisplayPort PCM playback bridge for
 * venus_guestd. Talks directly to /dev/snd/pcmC<card>D<dev>p via standard
 * Linux ALSA UAPI ioctls (zero external libasound dependency).
 */

#ifndef _VENUS_GUESTD_AUDIO_H_
#define _VENUS_GUESTD_AUDIO_H_

#ifdef __linux__
#include <sound/asound.h>
#endif

struct guest_audio_state {
	bool initialized;
	bool hw_audio_active;
	uint32_t device_count;
	struct venus_audio_device_info devices[VENUS_AUDIO_MAX_DEVICES];

	/* Single active playback stream (channel-owned for isolation) */
	bool stream_open;
	uint32_t stream_id;
	uint32_t next_stream_id;
	uint32_t owner_ch;
	uint32_t device_id;
	int pcm_fd;
	bool virtual_stream;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t client_format;	/* VENUS_AUDIO_FMT_* */
	uint32_t hw_format;	/* VENUS_AUDIO_FMT_S16_LE or S32_LE */
	uint32_t period_frames;
	uint32_t buffer_frames;
	uint32_t xrun_count;
	uint64_t total_frames;
	uint8_t conv_buf[VENUS_AUDIO_MAX_WRITE_BYTES * 2U];
};


static inline uint32_t
audio_bytes_per_sample(uint32_t fmt)
{
	switch (fmt) {
		case VENUS_AUDIO_FMT_S16_LE:
			return 2U;
		case VENUS_AUDIO_FMT_S32_LE:
		case VENUS_AUDIO_FMT_F32_LE:
			return 4U;
		default:
			return 0U;
	}
}


static inline bool
audio_rate_valid(uint32_t rate)
{
	return rate == 44100U || rate == 48000U || rate == 96000U || rate == 192000U;
}


static inline bool
audio_channels_valid(uint32_t ch)
{
	return ch == 2U || ch == 6U || ch == 8U;
}


#ifdef __linux__
static void
audio_hw_param_set_mask(struct snd_pcm_hw_params *params, unsigned int var,
	unsigned int val)
{
	struct snd_mask *m = &params->masks[var - SNDRV_PCM_HW_PARAM_FIRST_MASK];
	memset(m->bits, 0, sizeof(m->bits));
	if (val < SNDRV_MASK_MAX)
		m->bits[val / 32U] |= (1U << (val % 32U));
}


static void
audio_hw_param_set_interval(struct snd_pcm_hw_params *params, unsigned int var,
	unsigned int min_v, unsigned int max_v)
{
	struct snd_interval *iv =
		&params->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
	iv->min = min_v;
	iv->max = max_v;
	iv->openmin = 0;
	iv->openmax = 0;
	iv->integer = 1;
	iv->empty = 0;
}


static unsigned int
audio_hw_param_get_interval(const struct snd_pcm_hw_params *params,
	unsigned int var)
{
	const struct snd_interval *iv =
		&params->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
	return iv->min;
}


static void
audio_hw_params_any(struct snd_pcm_hw_params *params)
{
	memset(params, 0, sizeof(*params));
	for (unsigned int i = SNDRV_PCM_HW_PARAM_FIRST_MASK;
	     i <= SNDRV_PCM_HW_PARAM_LAST_MASK; i++) {
		struct snd_mask *m = &params->masks[i - SNDRV_PCM_HW_PARAM_FIRST_MASK];
		memset(m->bits, 0xFF, sizeof(m->bits));
	}
	for (unsigned int i = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL;
	     i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; i++) {
		struct snd_interval *iv =
			&params->intervals[i - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
		iv->min = 0;
		iv->max = UINT32_MAX;
		iv->openmin = 0;
		iv->openmax = 0;
		iv->integer = 0;
		iv->empty = 0;
	}
	params->rmask = ~0U;
	params->cmask = 0U;
	params->info = ~0U;
}


static bool
audio_probe_eld_connected(uint32_t card, uint32_t dev_idx, char *mon_name,
	size_t mon_cap)
{
	char dirpath[128];
	snprintf(dirpath, sizeof(dirpath), "/proc/asound/card%u", card);
	DIR *d = opendir(dirpath);
	if (d == NULL)
		return false;

	bool any_present = false;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "eld#", 4) != 0)
			continue;
		char fpath[256];
		int fn = snprintf(fpath, sizeof(fpath), "%s/%s", dirpath, de->d_name);
		if (fn <= 0 || (size_t)fn >= sizeof(fpath))
			continue;
		FILE *f = fopen(fpath, "r");
		if (f == NULL)
			continue;
		bool present = false;
		bool valid = false;
		char line[128];
		char found_name[48];
		found_name[0] = '\0';
		while (fgets(line, sizeof(line), f) != NULL) {
			if (strncmp(line, "monitor_present", 15) == 0 &&
			    strstr(line, "1") != NULL) {
				present = true;
			} else if (strncmp(line, "eld_valid", 9) == 0 &&
			    strstr(line, "1") != NULL) {
				valid = true;
			} else if (strncmp(line, "monitor_name", 12) == 0) {
				char *p = line + 12;
				while (*p == ' ' || *p == '\t')
					p++;
				size_t len = strcspn(p, "\r\n");
				if (len > 0) {
					if (len >= sizeof(found_name))
						len = sizeof(found_name) - 1;
					memcpy(found_name, p, len);
					found_name[len] = '\0';
				}
			}
		}
		fclose(f);
		if (present && valid) {
			any_present = true;
			if (mon_name != NULL && mon_cap > 0 && found_name[0] != '\0')
				snprintf(mon_name, mon_cap, "%s", found_name);
		}
	}
	closedir(d);
	(void)dev_idx;
	return any_present;
}


static bool
audio_hw_configure(int fd, uint32_t rate, uint32_t channels,
	uint32_t *io_hw_fmt, uint32_t *io_period_frames,
	uint32_t *out_buffer_frames)
{
	uint32_t try_fmts[2];
	if (*io_hw_fmt == VENUS_AUDIO_FMT_S32_LE) {
		try_fmts[0] = VENUS_AUDIO_FMT_S32_LE;
		try_fmts[1] = VENUS_AUDIO_FMT_S16_LE;
	} else {
		try_fmts[0] = VENUS_AUDIO_FMT_S16_LE;
		try_fmts[1] = VENUS_AUDIO_FMT_S32_LE;
	}

	for (int f = 0; f < 2; f++) {
		unsigned int alsa_fmt = (try_fmts[f] == VENUS_AUDIO_FMT_S32_LE)
			? SNDRV_PCM_FORMAT_S32_LE : SNDRV_PCM_FORMAT_S16_LE;

		struct snd_pcm_hw_params hw;
		audio_hw_params_any(&hw);
		audio_hw_param_set_mask(&hw, SNDRV_PCM_HW_PARAM_ACCESS,
			SNDRV_PCM_ACCESS_RW_INTERLEAVED);
		audio_hw_param_set_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, alsa_fmt);
		audio_hw_param_set_mask(&hw, SNDRV_PCM_HW_PARAM_SUBFORMAT,
			SNDRV_PCM_SUBFORMAT_STD);
		audio_hw_param_set_interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS,
			channels, channels);
		audio_hw_param_set_interval(&hw, SNDRV_PCM_HW_PARAM_RATE, rate, rate);
		audio_hw_param_set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
			*io_period_frames, 4096U);
		audio_hw_param_set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIODS, 2U, 8U);

		if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0)
			continue;

		uint32_t pframes = audio_hw_param_get_interval(&hw,
			SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
		uint32_t bframes = audio_hw_param_get_interval(&hw,
			SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
		if (pframes == 0)
			pframes = *io_period_frames;
		if (bframes < pframes)
			bframes = pframes * 4U;

		struct snd_pcm_sw_params sw;
		memset(&sw, 0, sizeof(sw));
		sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
		sw.period_step = 1;
		sw.avail_min = pframes;
		sw.start_threshold = pframes;
		sw.stop_threshold = bframes;
		sw.silence_threshold = 0;
		sw.silence_size = 0;
		sw.boundary = (snd_pcm_uframes_t)bframes * 1024UL;
		if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0)
			continue;

		if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0)
			continue;

		*io_hw_fmt = try_fmts[f];
		*io_period_frames = pframes;
		*out_buffer_frames = bframes;
		return true;
	}
	return false;
}
#endif /* __linux__ */


static void
guestd_audio_probe(struct guestd_state *g)
{
	if (g->audio == NULL) {
		g->audio = (struct guest_audio_state *)calloc(1, sizeof(*g->audio));
		if (g->audio == NULL)
			return;
		g->audio->pcm_fd = -1;
	}
	struct guest_audio_state *a = g->audio;
	if (a->stream_open)
		return;

	a->device_count = 0;
	a->hw_audio_active = false;
	memset(a->devices, 0, sizeof(a->devices));

#ifdef __linux__
	if (!g->loopback) {
		DIR *d = opendir("/dev/snd");
		if (d != NULL) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL &&
			       a->device_count < VENUS_AUDIO_MAX_DEVICES) {
				unsigned int card = 0, dev = 0;
				char dirch = '\0';
				if (sscanf(de->d_name, "pcmC%uD%u%c",
				    &card, &dev, &dirch) == 3 && dirch == 'p') {
					uint32_t idx = a->device_count++;
					struct venus_audio_device_info *di = &a->devices[idx];
					di->device_id = idx;
					di->alsa_card = card;
					di->alsa_device = dev;
					di->max_channels = 8U;
					di->rates_mask = VENUS_AUDIO_RATE_44100
						| VENUS_AUDIO_RATE_48000
						| VENUS_AUDIO_RATE_96000
						| VENUS_AUDIO_RATE_192000;
					char mon[48];
					mon[0] = '\0';
					di->connected = audio_probe_eld_connected(card, dev,
						mon, sizeof(mon)) ? 1U : 0U;
					if (mon[0] != '\0') {
						snprintf(di->name, sizeof(di->name),
							"HDMI/DP %.24s (c%ud%u)", mon, card & 0xFFU, dev & 0xFFU);
					} else {
						snprintf(di->name, sizeof(di->name),
							"HDMI/DP Digital Audio (c%ud%u)", card & 0xFFU, dev & 0xFFU);
					}
					a->hw_audio_active = true;
				}
			}
			closedir(d);

			/* Deterministic sort: connected sinks first, then (card, device) ascending */
			for (uint32_t i = 0; i < a->device_count; i++) {
				for (uint32_t j = i + 1; j < a->device_count; j++) {
					const struct venus_audio_device_info *di = &a->devices[i];
					const struct venus_audio_device_info *dj = &a->devices[j];
					bool swap = false;
					if (dj->connected > di->connected) {
						swap = true;
					} else if (dj->connected == di->connected) {
						if (dj->alsa_card < di->alsa_card ||
						    (dj->alsa_card == di->alsa_card &&
						     dj->alsa_device < di->alsa_device)) {
							swap = true;
						}
					}
					if (swap) {
						struct venus_audio_device_info tmp = a->devices[i];
						a->devices[i] = a->devices[j];
						a->devices[j] = tmp;
					}
				}
			}
			for (uint32_t i = 0; i < a->device_count; i++)
				a->devices[i].device_id = i;
		}
	}
#endif

	if (a->device_count == 0 && g->loopback) {
		struct venus_audio_device_info *di = &a->devices[0];
		di->device_id = 0;
		di->alsa_card = 0;
		di->alsa_device = 3;
		di->connected = 1U;
		di->max_channels = 8U;
		di->rates_mask = VENUS_AUDIO_RATE_44100 | VENUS_AUDIO_RATE_48000
			| VENUS_AUDIO_RATE_96000 | VENUS_AUDIO_RATE_192000;
		snprintf(di->name, sizeof(di->name), "Virtual HDMI/DP Audio");
		a->device_count = 1U;
	}

	if (!a->initialized) {
		a->initialized = true;
		if (a->hw_audio_active) {
			fprintf(stderr, "venus_guestd: HDMI/DP ALSA audio ready (%u playback device(s))\n",
				a->device_count);
		}
	}
}


static void
guestd_audio_close_stream_internal(struct guest_audio_state *a)
{
	if (a == NULL || !a->stream_open)
		return;
	if (a->pcm_fd >= 0) {
#ifdef __linux__
		(void)ioctl(a->pcm_fd, SNDRV_PCM_IOCTL_DROP);
#endif
		close(a->pcm_fd);
		a->pcm_fd = -1;
	}
	a->stream_open = false;
	a->stream_id = 0;
	a->owner_ch = 0;
	a->virtual_stream = false;
}


static void
guestd_audio_cleanup_channel(struct guestd_state *g, uint32_t ch)
{
	if (g == NULL || g->audio == NULL)
		return;
	if (g->audio->stream_open && g->audio->owner_ch == ch)
		guestd_audio_close_stream_internal(g->audio);
}


static void
guestd_audio_shutdown(struct guestd_state *g)
{
	if (g == NULL || g->audio == NULL)
		return;
	guestd_audio_close_stream_internal(g->audio);
	free(g->audio);
	g->audio = NULL;
}


static void
guestd_handle_audio_query(struct guestd_state *g, const struct venus_msg_header *req)
{
	guestd_audio_probe(g);
	if (g->audio == NULL) {
		send_generic_reply(g, req, VENUS_ERR_NOMEM);
		return;
	}

	struct guest_audio_state *a = g->audio;
	struct venus_msg_header rsp_hdr;
	struct venus_rsp_audio_query rsp;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	memset(&rsp, 0, sizeof(rsp));
	rsp_hdr.opcode = VENUS_RSP_AUDIO_QUERY;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;
	rsp_hdr.status = VENUS_OK;
	rsp.device_count = a->device_count;
	rsp.active_stream_id = a->stream_open ? a->stream_id : 0U;
	rsp.hw_audio_active = a->hw_audio_active ? 1U : 0U;
	for (uint32_t i = 0; i < a->device_count && i < VENUS_AUDIO_MAX_DEVICES; i++)
		rsp.devices[i] = a->devices[i];
	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}


static void
guestd_handle_audio_open(struct guestd_state *g, const struct venus_msg_header *req,
	const uint8_t *payload)
{
	guestd_audio_probe(g);
	if (g->audio == NULL || req->payload_size < sizeof(struct venus_cmd_audio_open)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	struct guest_audio_state *a = g->audio;
	if (a->stream_open) {
		send_generic_reply(g, req, VENUS_ERR_BUSY);
		return;
	}

	struct venus_cmd_audio_open cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	if (cmd.device_id >= a->device_count ||
	    !audio_rate_valid(cmd.sample_rate) ||
	    !audio_channels_valid(cmd.channels) ||
	    audio_bytes_per_sample(cmd.format) == 0 ||
	    (cmd.period_frames != 0 && (cmd.period_frames < 256U || cmd.period_frames > 4096U))) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	uint32_t period = cmd.period_frames ? cmd.period_frames : 512U;
	uint32_t buffer = period * 4U;
	uint32_t hw_fmt = (cmd.format == VENUS_AUDIO_FMT_S32_LE)
		? VENUS_AUDIO_FMT_S32_LE : VENUS_AUDIO_FMT_S16_LE;
	int fd = -1;
	bool is_virt = !a->hw_audio_active;

#ifdef __linux__
	if (!is_virt) {
		const struct venus_audio_device_info *di = &a->devices[cmd.device_id];
		char devpath[64];
		snprintf(devpath, sizeof(devpath), "/dev/snd/pcmC%uD%up",
			di->alsa_card, di->alsa_device);
		fd = open(devpath, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) {
			send_generic_reply(g, req, venus_from_errno(errno));
			return;
		}
		if (!audio_hw_configure(fd, cmd.sample_rate, cmd.channels,
		    &hw_fmt, &period, &buffer)) {
			close(fd);
			send_generic_reply(g, req, VENUS_ERR_IO);
			return;
		}
	}
#endif

	a->next_stream_id++;
	if (a->next_stream_id == 0)
		a->next_stream_id = 1;
	a->stream_open = true;
	a->stream_id = a->next_stream_id;
	a->owner_ch = g->active_ch;
	a->device_id = cmd.device_id;
	a->pcm_fd = fd;
	a->virtual_stream = is_virt;
	a->sample_rate = cmd.sample_rate;
	a->channels = cmd.channels;
	a->client_format = cmd.format;
	a->hw_format = hw_fmt;
	a->period_frames = period;
	a->buffer_frames = buffer;
	a->xrun_count = 0;
	a->total_frames = 0;

	struct venus_msg_header rsp_hdr;
	struct venus_rsp_audio_open rsp;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	memset(&rsp, 0, sizeof(rsp));
	rsp_hdr.opcode = VENUS_RSP_AUDIO_OPEN;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;
	rsp_hdr.status = VENUS_OK;
	rsp.stream_id = a->stream_id;
	rsp.sample_rate = a->sample_rate;
	rsp.channels = a->channels;
	rsp.format = a->client_format;
	rsp.period_frames = a->period_frames;
	rsp.buffer_frames = a->buffer_frames;
	rsp.latency_us = (uint32_t)(((uint64_t)a->buffer_frames * 1000000ULL)
		/ a->sample_rate);
	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}


static void
guestd_handle_audio_write(struct guestd_state *g, const struct venus_msg_header *req,
	const uint8_t *payload)
{
	if (g->audio == NULL || req->payload_size < sizeof(struct venus_cmd_audio_write)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	struct guest_audio_state *a = g->audio;
	struct venus_cmd_audio_write cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	if (!a->stream_open || cmd.stream_id != a->stream_id) {
		send_generic_reply(g, req, VENUS_ERR_NOENT);
		return;
	}
	if (a->owner_ch != g->active_ch) {
		send_generic_reply(g, req, VENUS_ERR_PERM);
		return;
	}
	if ((cmd.flags & ~VENUS_AUDIO_WRITE_VALID_FLAGS) != 0 ||
	    cmd.byte_length > VENUS_AUDIO_MAX_WRITE_BYTES ||
	    req->payload_size < sizeof(cmd) + cmd.byte_length) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	uint32_t bps = audio_bytes_per_sample(a->client_format);
	uint64_t expected_bytes = (uint64_t)cmd.frames * (uint64_t)a->channels
		* (uint64_t)bps;
	if (expected_bytes != (uint64_t)cmd.byte_length) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	const uint8_t *pcm = payload + sizeof(cmd);
	uint32_t written = 0;
	uint32_t delay = 0;

	if (a->virtual_stream) {
		written = cmd.frames;
		a->total_frames += written;
		delay = ((cmd.flags & (VENUS_AUDIO_WRITE_FLAG_DRAIN | VENUS_AUDIO_WRITE_FLAG_DROP)) != 0)
			? 0U : a->period_frames;
	} else {
#ifdef __linux__
		if ((cmd.flags & VENUS_AUDIO_WRITE_FLAG_DROP) != 0) {
			(void)ioctl(a->pcm_fd, SNDRV_PCM_IOCTL_DROP);
			(void)ioctl(a->pcm_fd, SNDRV_PCM_IOCTL_PREPARE);
		}
		if (cmd.frames > 0) {
			/* Convert F32_LE / S16_LE / S32_LE to negotiated hw_format if needed */
			const void *src_buf = pcm;
			uint32_t total_samples = cmd.frames * a->channels;

			if (a->client_format == VENUS_AUDIO_FMT_F32_LE &&
			    a->hw_format == VENUS_AUDIO_FMT_S16_LE) {
				int16_t *sp = (int16_t *)a->conv_buf;
				for (uint32_t i = 0; i < total_samples; i++) {
					float v = 0.0f;
					memcpy(&v, pcm + (size_t)i * sizeof(float), sizeof(float));
					if (v > 1.0f) v = 1.0f;
					else if (v < -1.0f) v = -1.0f;
					else if (!(v >= -1.0f && v <= 1.0f)) v = 0.0f;
					sp[i] = (int16_t)(v * 32767.0f);
				}
				src_buf = a->conv_buf;
			} else if (a->client_format == VENUS_AUDIO_FMT_F32_LE &&
			    a->hw_format == VENUS_AUDIO_FMT_S32_LE) {
				int32_t *sp = (int32_t *)a->conv_buf;
				for (uint32_t i = 0; i < total_samples; i++) {
					float v = 0.0f;
					memcpy(&v, pcm + (size_t)i * sizeof(float), sizeof(float));
					if (v > 1.0f) v = 1.0f;
					else if (v < -1.0f) v = -1.0f;
					else if (!(v >= -1.0f && v <= 1.0f)) v = 0.0f;
					sp[i] = (int32_t)(v * 2147483520.0f);
				}
				src_buf = a->conv_buf;
			} else if (a->client_format == VENUS_AUDIO_FMT_S16_LE &&
			    a->hw_format == VENUS_AUDIO_FMT_S32_LE) {
				int32_t *out32 = (int32_t *)a->conv_buf;
				for (uint32_t i = 0; i < total_samples; i++) {
					int16_t s16 = 0;
					memcpy(&s16, pcm + (size_t)i * sizeof(int16_t), sizeof(int16_t));
					out32[i] = (int32_t)((uint32_t)(uint16_t)s16 << 16);
				}
				src_buf = a->conv_buf;
			} else if (a->client_format == VENUS_AUDIO_FMT_S32_LE &&
			    a->hw_format == VENUS_AUDIO_FMT_S16_LE) {
				int16_t *out16 = (int16_t *)a->conv_buf;
				for (uint32_t i = 0; i < total_samples; i++) {
					int32_t s32 = 0;
					memcpy(&s32, pcm + (size_t)i * sizeof(int32_t), sizeof(int32_t));
					out16[i] = (int16_t)(s32 >> 16);
				}
				src_buf = a->conv_buf;
			}

			struct snd_xferi xfer;
			memset(&xfer, 0, sizeof(xfer));
			xfer.buf = (void *)(uintptr_t)src_buf;
			xfer.frames = (snd_pcm_uframes_t)cmd.frames;
			int rc = ioctl(a->pcm_fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer);
			if (rc < 0 && errno == EPIPE) {
				a->xrun_count++;
				(void)ioctl(a->pcm_fd, SNDRV_PCM_IOCTL_PREPARE);
				xfer.result = 0;
				rc = ioctl(a->pcm_fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer);
			}
			if (rc == 0 && xfer.result > 0) {
				written = (uint32_t)xfer.result;
				a->total_frames += written;
			} else if (rc < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
				send_generic_reply(g, req, venus_from_errno(errno));
				return;
			}
		}
		if ((cmd.flags & VENUS_AUDIO_WRITE_FLAG_DRAIN) != 0)
			(void)ioctl(a->pcm_fd, SNDRV_PCM_IOCTL_DRAIN);
		snd_pcm_sframes_t hw_delay = 0;
		if (ioctl(a->pcm_fd, SNDRV_PCM_IOCTL_DELAY, &hw_delay) == 0 && hw_delay > 0)
			delay = (uint32_t)hw_delay;
#endif
	}

	struct venus_msg_header rsp_hdr;
	struct venus_rsp_audio_write rsp;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	memset(&rsp, 0, sizeof(rsp));
	rsp_hdr.opcode = VENUS_RSP_AUDIO_WRITE;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;
	rsp_hdr.status = VENUS_OK;
	rsp.frames_written = written;
	rsp.delay_frames = delay;
	rsp.xrun_count = a->xrun_count;
	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}


static void
guestd_handle_audio_close(struct guestd_state *g, const struct venus_msg_header *req,
	const uint8_t *payload)
{
	if (g->audio == NULL || req->payload_size < sizeof(struct venus_cmd_audio_close)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct guest_audio_state *a = g->audio;
	struct venus_cmd_audio_close cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	if (!a->stream_open || cmd.stream_id != a->stream_id) {
		send_generic_reply(g, req, VENUS_ERR_NOENT);
		return;
	}
	if (a->owner_ch != g->active_ch) {
		send_generic_reply(g, req, VENUS_ERR_PERM);
		return;
	}
	guestd_audio_close_stream_internal(a);
	send_generic_reply(g, req, VENUS_OK);
}

#endif /* _VENUS_GUESTD_AUDIO_H_ */
