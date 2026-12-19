/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Guest-side VA-API hardware video decode helper (libvenus_vaapi.so).
 * Runs exclusively inside the external Linux microVM guest image and links
 * minimal LGPL FFmpeg (libavcodec/libavutil/libswscale) + libva/libva-drm.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <va/va.h>
#include <va/va_drm.h>

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>

#include <graphics/venus/venus_protocol.h>
#include "venus_vaapi_abi.h"

struct vaapi_ctx {
	int drm_fd;
	VADisplay va_dpy;
	AVBufferRef *hw_device_ctx;
	struct venus_vaapi_caps caps;
	bool allow_sw_fallback;
};

struct vaapi_session {
	AVCodecContext *avctx;
	AVPacket *pkt;
	AVFrame *hw_frame;
	AVFrame *sw_frame;
	struct SwsContext *sws;
	int sws_src_w;
	int sws_src_h;
	enum AVPixelFormat sws_src_fmt;
	enum AVPixelFormat sws_dst_fmt;
	bool use_vaapi;
	bool eof_sent;
};

static enum AVCodecID
venus_codec_to_av(uint32_t codec)
{
	switch (codec) {
		case VENUS_VIDEO_CODEC_H264:  return AV_CODEC_ID_H264;
		case VENUS_VIDEO_CODEC_HEVC:  return AV_CODEC_ID_HEVC;
		case VENUS_VIDEO_CODEC_VP9:   return AV_CODEC_ID_VP9;
		case VENUS_VIDEO_CODEC_AV1:   return AV_CODEC_ID_AV1;
		case VENUS_VIDEO_CODEC_MPEG2: return AV_CODEC_ID_MPEG2VIDEO;
		case VENUS_VIDEO_CODEC_VC1:   return AV_CODEC_ID_VC1;
		default:                      return AV_CODEC_ID_NONE;
	}
}

static enum AVPixelFormat
vaapi_get_format(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts)
{
	(void)ctx;
	for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
		if (*p == AV_PIX_FMT_VAAPI)
			return AV_PIX_FMT_VAAPI;
	}
	return AV_PIX_FMT_NONE;
}

static uint32_t
probe_vaapi_profiles(VADisplay dpy)
{
	uint32_t mask = 0;
	int max_profiles = vaMaxNumProfiles(dpy);
	if (max_profiles <= 0 || max_profiles > 256)
		return 0;

	VAProfile *profiles = calloc((size_t)max_profiles, sizeof(*profiles));
	if (profiles == NULL)
		return 0;

	int num_profiles = 0;
	if (vaQueryConfigProfiles(dpy, profiles, &num_profiles) == VA_STATUS_SUCCESS) {
		for (int i = 0; i < num_profiles && i < max_profiles; i++) {
			VAEntrypoint eps[16];
			int num_eps = 0;
			if (vaQueryConfigEntrypoints(dpy, profiles[i], eps, &num_eps) != VA_STATUS_SUCCESS)
				continue;
			bool has_vld = false;
			for (int j = 0; j < num_eps && j < 16; j++) {
				if (eps[j] == VAEntrypointVLD) {
					has_vld = true;
					break;
				}
			}
			if (!has_vld)
				continue;
			switch (profiles[i]) {
				case VAProfileH264Main:
				case VAProfileH264High:
				case VAProfileH264ConstrainedBaseline:
					mask |= VENUS_VIDEO_CODEC_BIT(VENUS_VIDEO_CODEC_H264);
					break;
				case VAProfileHEVCMain:
				case VAProfileHEVCMain10:
					mask |= VENUS_VIDEO_CODEC_BIT(VENUS_VIDEO_CODEC_HEVC);
					break;
				case VAProfileVP9Profile0:
				case VAProfileVP9Profile2:
					mask |= VENUS_VIDEO_CODEC_BIT(VENUS_VIDEO_CODEC_VP9);
					break;
#ifdef VAProfileAV1Profile0
				case VAProfileAV1Profile0:
					mask |= VENUS_VIDEO_CODEC_BIT(VENUS_VIDEO_CODEC_AV1);
					break;
#endif
				case VAProfileMPEG2Simple:
				case VAProfileMPEG2Main:
					mask |= VENUS_VIDEO_CODEC_BIT(VENUS_VIDEO_CODEC_MPEG2);
					break;
				case VAProfileVC1Simple:
				case VAProfileVC1Main:
				case VAProfileVC1Advanced:
					mask |= VENUS_VIDEO_CODEC_BIT(VENUS_VIDEO_CODEC_VC1);
					break;
				default:
					break;
			}
		}
	}
	free(profiles);
	return mask;
}

__attribute__((visibility("default")))
void *
venus_vaapi_init(const char *drm_render_node, bool allow_sw_fallback,
	struct venus_vaapi_caps *out_caps)
{
	av_log_set_level(AV_LOG_ERROR);

	struct vaapi_ctx *c = calloc(1, sizeof(*c));
	if (c == NULL)
		return NULL;
	c->drm_fd = -1;
	c->allow_sw_fallback = allow_sw_fallback;
	c->caps.abi_version = VENUS_VAAPI_ABI_VERSION;
	c->caps.max_width = 4096U;
	c->caps.max_height = 4096U;
	c->caps.pixfmt_mask = (1U << VENUS_VIDEO_PIXFMT_NV12) |
		(1U << VENUS_VIDEO_PIXFMT_BGRA32);

	const char *node = (drm_render_node != NULL && drm_render_node[0] != '\0')
		? drm_render_node : "/dev/dri/renderD128";
	if (getenv("LIBVA_DRIVERS_PATH") == NULL)
		setenv("LIBVA_DRIVERS_PATH", "/usr/lib/x86_64-linux-gnu/dri", 0);

	int fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd >= 0) {
		VADisplay dpy = vaGetDisplayDRM(fd);
		int major = 0, minor = 0;
		if (dpy != NULL && vaInitialize(dpy, &major, &minor) == VA_STATUS_SUCCESS) {
			uint32_t mask = probe_vaapi_profiles(dpy);
			AVBufferRef *hw_ctx = NULL;
			if (mask != 0 &&
			    av_hwdevice_ctx_create(&hw_ctx, AV_HWDEVICE_TYPE_VAAPI,
			        node, NULL, 0) >= 0) {
				c->drm_fd = fd;
				c->va_dpy = dpy;
				c->hw_device_ctx = hw_ctx;
				c->caps.hw_backend = 1U;
				c->caps.codec_mask = mask;
				const char *vendor = vaQueryVendorString(dpy);
				snprintf(c->caps.driver_name, sizeof(c->caps.driver_name),
					"%s", vendor != NULL ? vendor : "vaapi");
				fprintf(stderr, "venus_vaapi: VA-API %d.%d ready '%s' (codecs=0x%x)\n",
					major, minor, c->caps.driver_name, c->caps.codec_mask);
			} else {
				vaTerminate(dpy);
				close(fd);
			}
		} else {
			close(fd);
		}
	}

	if (c->caps.hw_backend == 0) {
		if (!allow_sw_fallback) {
			free(c);
			return NULL;
		}
		/* Loopback TDD mode: advertise codecs compiled into libavcodec */
		uint32_t sw_mask = 0;
		for (uint32_t cid = VENUS_VIDEO_CODEC_H264; cid <= VENUS_VIDEO_CODEC_VC1; cid++) {
			if (avcodec_find_decoder(venus_codec_to_av(cid)) != NULL)
				sw_mask |= VENUS_VIDEO_CODEC_BIT(cid);
		}
		if (sw_mask == 0) {
			free(c);
			return NULL;
		}
		c->caps.codec_mask = sw_mask;
		snprintf(c->caps.driver_name, sizeof(c->caps.driver_name),
			"sw-test-loopback");
	}

	if (out_caps != NULL)
		*out_caps = c->caps;
	return c;
}

__attribute__((visibility("default")))
void
venus_vaapi_shutdown(void *ctx)
{
	struct vaapi_ctx *c = (struct vaapi_ctx *)ctx;
	if (c == NULL)
		return;
	if (c->hw_device_ctx != NULL)
		av_buffer_unref(&c->hw_device_ctx);
	if (c->va_dpy != NULL)
		vaTerminate(c->va_dpy);
	if (c->drm_fd >= 0)
		close(c->drm_fd);
	free(c);
}

__attribute__((visibility("default")))
void *
venus_vaapi_session_create(void *ctx, uint32_t codec, uint32_t width,
	uint32_t height, const uint8_t *extradata, uint32_t extradata_size,
	uint32_t *out_hw_active)
{
	struct vaapi_ctx *c = (struct vaapi_ctx *)ctx;
	if (c == NULL)
		return NULL;
	if ((c->caps.codec_mask & VENUS_VIDEO_CODEC_BIT(codec)) == 0)
		return NULL;
	enum AVCodecID av_id = venus_codec_to_av(codec);
	if (av_id == AV_CODEC_ID_NONE)
		return NULL;

	const AVCodec *dec = avcodec_find_decoder(av_id);
	if (dec == NULL)
		return NULL;

	struct vaapi_session *s = calloc(1, sizeof(*s));
	if (s == NULL)
		return NULL;

	s->avctx = avcodec_alloc_context3(dec);
	s->pkt = av_packet_alloc();
	s->hw_frame = av_frame_alloc();
	s->sw_frame = av_frame_alloc();
	if (s->avctx == NULL || s->pkt == NULL || s->hw_frame == NULL || s->sw_frame == NULL)
		goto fail;

	s->avctx->width = (int)width;
	s->avctx->height = (int)height;
	s->avctx->thread_count = (c->hw_device_ctx != NULL) ? 1 : 2;
	s->avctx->pkt_timebase = (AVRational){ 1, 1000000 };

	if (extradata != NULL && extradata_size > 0) {
		s->avctx->extradata = av_mallocz((size_t)extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (s->avctx->extradata == NULL)
			goto fail;
		memcpy(s->avctx->extradata, extradata, extradata_size);
		s->avctx->extradata_size = (int)extradata_size;
	}

	if (c->hw_device_ctx != NULL) {
		s->avctx->hw_device_ctx = av_buffer_ref(c->hw_device_ctx);
		if (s->avctx->hw_device_ctx == NULL)
			goto fail;
		s->avctx->get_format = vaapi_get_format;
		s->use_vaapi = true;
	}

	if (avcodec_open2(s->avctx, dec, NULL) < 0)
		goto fail;

	if (out_hw_active != NULL)
		*out_hw_active = s->use_vaapi ? 1U : 0U;
	return s;

fail:
	if (s->avctx != NULL)
		avcodec_free_context(&s->avctx);
	if (s->pkt != NULL)
		av_packet_free(&s->pkt);
	if (s->hw_frame != NULL)
		av_frame_free(&s->hw_frame);
	if (s->sw_frame != NULL)
		av_frame_free(&s->sw_frame);
	free(s);
	return NULL;
}

static int
copy_frame_to_output(struct vaapi_session *s, const AVFrame *src,
	uint32_t out_pixfmt, uint8_t *out_buf, size_t out_buf_size,
	struct venus_vaapi_frame_info *out_info)
{
	if (src->width <= 0 || src->height <= 0 ||
	    (uint32_t)src->width > VENUS_VIDEO_MAX_DIMENSION ||
	    (uint32_t)src->height > VENUS_VIDEO_MAX_DIMENSION)
		return VENUS_ERR_INVALID;

	uint32_t w = (uint32_t)src->width;
	uint32_t h = (uint32_t)src->height;

	if (out_pixfmt == VENUS_VIDEO_PIXFMT_NV12) {
		uint32_t y_stride = (w + 63U) & ~63U;
		uint32_t uv_h = (h + 1U) / 2U;
		uint64_t y_bytes = (uint64_t)y_stride * (uint64_t)h;
		uint64_t uv_bytes = (uint64_t)y_stride * (uint64_t)uv_h;
		uint64_t total = y_bytes + uv_bytes;
		if (total > out_buf_size || total > UINT32_MAX)
			return VENUS_ERR_NOBUFS;

		uint8_t *dst_y = out_buf;
		uint8_t *dst_uv = out_buf + y_bytes;
		uint32_t uv_w = (w + 1U) & ~1U;
		if (src->format == AV_PIX_FMT_NV12 && src->data[0] != NULL && src->data[1] != NULL &&
		    src->linesize[0] >= (int)w && src->linesize[1] >= (int)uv_w) {
			for (uint32_t y = 0; y < h; y++)
				memcpy(dst_y + (size_t)y * y_stride,
					src->data[0] + (size_t)y * (size_t)src->linesize[0], w);
			for (uint32_t y = 0; y < uv_h; y++)
				memcpy(dst_uv + (size_t)y * y_stride,
					src->data[1] + (size_t)y * (size_t)src->linesize[1], uv_w);
		} else {
			if (s->sws == NULL || s->sws_src_w != (int)w || s->sws_src_h != (int)h ||
			    s->sws_src_fmt != (enum AVPixelFormat)src->format ||
			    s->sws_dst_fmt != AV_PIX_FMT_NV12) {
				if (s->sws != NULL)
					sws_freeContext(s->sws);
				s->sws = sws_getContext((int)w, (int)h, (enum AVPixelFormat)src->format,
					(int)w, (int)h, AV_PIX_FMT_NV12, SWS_BILINEAR, NULL, NULL, NULL);
				s->sws_src_w = (int)w;
				s->sws_src_h = (int)h;
				s->sws_src_fmt = (enum AVPixelFormat)src->format;
				s->sws_dst_fmt = AV_PIX_FMT_NV12;
			}
			if (s->sws == NULL)
				return VENUS_ERR_NOMEM;
			uint8_t *dst_planes[4] = { dst_y, dst_uv, NULL, NULL };
			int dst_lines[4] = { (int)y_stride, (int)y_stride, 0, 0 };
			sws_scale(s->sws, (const uint8_t *const *)src->data, src->linesize,
				0, (int)h, dst_planes, dst_lines);
		}
		out_info->width = w;
		out_info->height = h;
		out_info->stride = y_stride;
		out_info->uv_offset = (uint32_t)y_bytes;
		out_info->uv_stride = y_stride;
		out_info->out_pixfmt = VENUS_VIDEO_PIXFMT_NV12;
		out_info->frame_bytes = (uint32_t)total;
		return 0;
	}

	if (out_pixfmt == VENUS_VIDEO_PIXFMT_BGRA32) {
		uint32_t stride = w * 4U;
		uint64_t total = (uint64_t)stride * (uint64_t)h;
		if (total > out_buf_size || total > UINT32_MAX)
			return VENUS_ERR_NOBUFS;

		if (s->sws == NULL || s->sws_src_w != (int)w || s->sws_src_h != (int)h ||
		    s->sws_src_fmt != (enum AVPixelFormat)src->format ||
		    s->sws_dst_fmt != AV_PIX_FMT_BGRA) {
			if (s->sws != NULL)
				sws_freeContext(s->sws);
			s->sws = sws_getContext((int)w, (int)h, (enum AVPixelFormat)src->format,
				(int)w, (int)h, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
			s->sws_src_w = (int)w;
			s->sws_src_h = (int)h;
			s->sws_src_fmt = (enum AVPixelFormat)src->format;
			s->sws_dst_fmt = AV_PIX_FMT_BGRA;
		}
		if (s->sws == NULL)
			return VENUS_ERR_NOMEM;
		uint8_t *dst_planes[4] = { out_buf, NULL, NULL, NULL };
		int dst_lines[4] = { (int)stride, 0, 0, 0 };
		sws_scale(s->sws, (const uint8_t *const *)src->data, src->linesize,
			0, (int)h, dst_planes, dst_lines);

		out_info->width = w;
		out_info->height = h;
		out_info->stride = stride;
		out_info->uv_offset = 0;
		out_info->uv_stride = 0;
		out_info->out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
		out_info->frame_bytes = (uint32_t)total;
		return 0;
	}

	return VENUS_ERR_INVALID;
}

__attribute__((visibility("default")))
int
venus_vaapi_session_decode(void *ctx, void *sess, const uint8_t *pkt_data,
	uint32_t pkt_size, int64_t pts, uint32_t flags, uint32_t out_pixfmt,
	uint8_t *out_buf, size_t out_buf_size,
	struct venus_vaapi_frame_info *out_info)
{
	(void)ctx;
	struct vaapi_session *s = (struct vaapi_session *)sess;
	if (s == NULL || out_info == NULL || pkt_size > VENUS_VIDEO_MAX_PACKET_SIZE)
		return VENUS_ERR_INVALID;

	memset(out_info, 0, sizeof(*out_info));

	if ((flags & VENUS_VIDEO_DECODE_FLAG_RESET) != 0) {
		avcodec_flush_buffers(s->avctx);
		s->eof_sent = false;
		out_info->decode_status = VENUS_VIDEO_STATUS_NEED_MORE_DATA;
		return 0;
	}

	av_frame_unref(s->hw_frame);
	av_frame_unref(s->sw_frame);
	bool have_frame = false;

	int send_rc = 0;
	if ((flags & VENUS_VIDEO_DECODE_FLAG_FLUSH) != 0) {
		if (!s->eof_sent) {
			send_rc = avcodec_send_packet(s->avctx, NULL);
			s->eof_sent = true;
		}
	} else if (pkt_data != NULL && pkt_size > 0) {
		/* Allocate padded packet buffer (FFmpeg requires AV_INPUT_BUFFER_PADDING_SIZE). */
		av_packet_unref(s->pkt);
		if (av_new_packet(s->pkt, (int)pkt_size) < 0)
			return VENUS_ERR_NOMEM;
		memcpy(s->pkt->data, pkt_data, pkt_size);
		s->pkt->pts = pts;
		s->pkt->dts = pts;
		send_rc = avcodec_send_packet(s->avctx, s->pkt);
		if (send_rc == AVERROR(EAGAIN)) {
			/* Drain one queued frame first so the new packet is never dropped */
			if (avcodec_receive_frame(s->avctx, s->hw_frame) == 0) {
				have_frame = true;
				send_rc = avcodec_send_packet(s->avctx, s->pkt);
			}
		}
		av_packet_unref(s->pkt);
	}

	if (!have_frame && send_rc < 0 && send_rc != AVERROR(EAGAIN) && send_rc != AVERROR_EOF) {
		/* Malformed packet: report protocol error safely without crashing */
		out_info->decode_status = VENUS_VIDEO_STATUS_NEED_MORE_DATA;
		return VENUS_ERR_PROTO;
	}

	int rcv_rc = have_frame ? 0 : avcodec_receive_frame(s->avctx, s->hw_frame);
	if (rcv_rc == AVERROR(EAGAIN)) {
		out_info->decode_status = VENUS_VIDEO_STATUS_NEED_MORE_DATA;
		return 0;
	}
	if (rcv_rc == AVERROR_EOF) {
		out_info->decode_status = VENUS_VIDEO_STATUS_EOF;
		return 0;
	}
	if (rcv_rc < 0)
		return VENUS_ERR_PROTO;

	const AVFrame *src = s->hw_frame;
	if (s->hw_frame->format == AV_PIX_FMT_VAAPI) {
		if (av_hwframe_transfer_data(s->sw_frame, s->hw_frame, 0) < 0)
			return VENUS_ERR_IO;
		s->sw_frame->pts = s->hw_frame->pts;
		s->sw_frame->best_effort_timestamp = s->hw_frame->best_effort_timestamp;
		s->sw_frame->flags = s->hw_frame->flags;
		src = s->sw_frame;
	}

	int copy_rc = copy_frame_to_output(s, src, out_pixfmt, out_buf,
		out_buf_size, out_info);
	if (copy_rc != 0)
		return copy_rc;

	out_info->decode_status = VENUS_VIDEO_STATUS_FRAME_READY;
	out_info->pts = (src->best_effort_timestamp != AV_NOPTS_VALUE)
		? src->best_effort_timestamp : pts;
	out_info->interlaced = (src->flags & AV_FRAME_FLAG_INTERLACED) ? 1U : 0U;
	return 0;
}

__attribute__((visibility("default")))
void
venus_vaapi_session_destroy(void *ctx, void *sess)
{
	(void)ctx;
	struct vaapi_session *s = (struct vaapi_session *)sess;
	if (s == NULL)
		return;
	if (s->sws != NULL)
		sws_freeContext(s->sws);
	if (s->avctx != NULL)
		avcodec_free_context(&s->avctx);
	if (s->pkt != NULL)
		av_packet_free(&s->pkt);
	if (s->hw_frame != NULL)
		av_frame_free(&s->hw_frame);
	if (s->sw_frame != NULL)
		av_frame_free(&s->sw_frame);
	free(s);
}
