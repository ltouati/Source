/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Guest-side VA-API hardware video decode helper (libvenus_vaapi.so).
 * Runs exclusively inside the external Linux microVM guest image and links
 * minimal LGPL FFmpeg (libavcodec/libavutil/libswscale) + libva/libva-drm.
 *
 * Supports hardware VA-API VPP (VAEntrypointVideoProc) for GPU NV12->BGRA32
 * conversion, SSE4.1 MOVNTDQA WC readback for CPU SHM output, and zero-copy
 * DRM_PRIME_2 DMA-BUF export of ping-pong BGRA32 surfaces for Mode-B overlays.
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

#if defined(__x86_64__)
#include <smmintrin.h>
#endif

#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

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

#define VAAPI_VPP_SLOTS	2U

struct vaapi_ctx {
	int drm_fd;
	VADisplay va_dpy;
	AVBufferRef *hw_device_ctx;
	struct venus_vaapi_caps caps;
	bool allow_sw_fallback;
	bool has_vpp;
	bool has_bgra_img_fmt;
	VAImageFormat bgra_img_fmt;
	bool has_sse41;
};

struct vaapi_session {
	struct vaapi_ctx *owner;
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

	/* Hardware VA-API VPP (NV12 -> BGRA32) + ping-pong DMA-BUF export state */
	VAConfigID vpp_cfg;
	VAContextID vpp_ctx;
	VASurfaceID vpp_surfs[VAAPI_VPP_SLOTS];
	bool vpp_exported[VAAPI_VPP_SLOTS];
	uint32_t vpp_w;
	uint32_t vpp_h;
	uint32_t vpp_next_slot;
	uint32_t vpp_generation;
	bool vpp_ready;
	bool vpp_failed;
	bool vpp_dmabuf_failed;
	VAImage vpp_dl_img;
	bool vpp_dl_img_valid;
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

#if defined(__x86_64__)
__attribute__((target("sse4.1")))
static void
copy_from_wc_row_sse41(uint8_t *dst, const uint8_t *src, size_t len)
{
	size_t off = 0;
	uintptr_t mis = (uintptr_t)src & 15U;
	if (mis != 0) {
		size_t lead = 16U - mis;
		if (lead > len)
			lead = len;
		memcpy(dst, src, lead);
		off = lead;
	}
	/* 64-byte unrolled MOVNTDQA streaming loads from uncached/WC GTT */
	while (off + 64U <= len) {
		__m128i v0 = _mm_stream_load_si128((__m128i *)(src + off));
		__m128i v1 = _mm_stream_load_si128((__m128i *)(src + off + 16U));
		__m128i v2 = _mm_stream_load_si128((__m128i *)(src + off + 32U));
		__m128i v3 = _mm_stream_load_si128((__m128i *)(src + off + 48U));
		_mm_storeu_si128((__m128i *)(dst + off), v0);
		_mm_storeu_si128((__m128i *)(dst + off + 16U), v1);
		_mm_storeu_si128((__m128i *)(dst + off + 32U), v2);
		_mm_storeu_si128((__m128i *)(dst + off + 48U), v3);
		off += 64U;
	}
	while (off + 16U <= len) {
		__m128i v = _mm_stream_load_si128((__m128i *)(src + off));
		_mm_storeu_si128((__m128i *)(dst + off), v);
		off += 16U;
	}
	if (off < len)
		memcpy(dst + off, src + off, len - off);
}
#endif

static void
copy_from_wc_rows(const struct vaapi_ctx *c, uint8_t *dst, size_t dst_stride,
	const uint8_t *src, size_t src_stride, size_t row_bytes, uint32_t height)
{
#if defined(__x86_64__)
	if (c != NULL && c->has_sse41) {
		_mm_mfence();
		for (uint32_t y = 0; y < height; y++) {
			copy_from_wc_row_sse41(dst + (size_t)y * dst_stride,
				src + (size_t)y * src_stride, row_bytes);
		}
		_mm_mfence();
		return;
	}
#else
	(void)c;
#endif
	for (uint32_t y = 0; y < height; y++) {
		memcpy(dst + (size_t)y * dst_stride,
			src + (size_t)y * src_stride, row_bytes);
	}
}

static uint32_t
probe_vaapi_profiles(VADisplay dpy, bool *out_has_vpp)
{
	uint32_t mask = 0;
	*out_has_vpp = false;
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
			if (profiles[i] == VAProfileNone) {
				for (int j = 0; j < num_eps && j < 16; j++) {
					if (eps[j] == VAEntrypointVideoProc) {
						*out_has_vpp = true;
						break;
					}
				}
				continue;
			}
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

static bool
probe_vaapi_bgra_image_format(VADisplay dpy, VAImageFormat *out_fmt)
{
	int max_fmts = vaMaxNumImageFormats(dpy);
	if (max_fmts <= 0 || max_fmts > 128)
		return false;
	VAImageFormat *fmts = calloc((size_t)max_fmts, sizeof(*fmts));
	if (fmts == NULL)
		return false;
	int num_fmts = 0;
	bool found = false;
	if (vaQueryImageFormats(dpy, fmts, &num_fmts) == VA_STATUS_SUCCESS) {
		for (int i = 0; i < num_fmts && i < max_fmts; i++) {
			if (fmts[i].fourcc == VA_FOURCC_BGRA) {
				*out_fmt = fmts[i];
				found = true;
				break;
			}
		}
	}
	free(fmts);
	return found;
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
#if defined(__x86_64__)
	c->has_sse41 = (__builtin_cpu_supports("sse4.1") != 0);
#endif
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
			bool has_vpp = false;
			uint32_t mask = probe_vaapi_profiles(dpy, &has_vpp);
			AVBufferRef *hw_ctx = NULL;
			if (mask != 0) {
				/* Share the exact same VADisplay between FFmpeg decode and VA-API VPP. */
				hw_ctx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VAAPI);
				if (hw_ctx != NULL) {
					AVHWDeviceContext *dev_ctx = (AVHWDeviceContext *)hw_ctx->data;
					AVVAAPIDeviceContext *va_hwctx = (AVVAAPIDeviceContext *)dev_ctx->hwctx;
					va_hwctx->display = dpy;
					if (av_hwdevice_ctx_init(hw_ctx) < 0)
						av_buffer_unref(&hw_ctx);
				}
			}
			if (mask != 0 && hw_ctx != NULL) {
				c->drm_fd = fd;
				c->va_dpy = dpy;
				c->hw_device_ctx = hw_ctx;
				c->has_vpp = has_vpp;
				c->has_bgra_img_fmt = probe_vaapi_bgra_image_format(dpy,
					&c->bgra_img_fmt);
				c->caps.hw_backend = 1U;
				c->caps.codec_mask = mask;
				const char *vendor = vaQueryVendorString(dpy);
				snprintf(c->caps.driver_name, sizeof(c->caps.driver_name),
					"%s", vendor != NULL ? vendor : "vaapi");
				fprintf(stderr, "venus_vaapi: VA-API %d.%d ready '%s' (codecs=0x%x vpp=%d bgra_img=%d sse41=%d)\n",
					major, minor, c->caps.driver_name, c->caps.codec_mask,
					c->has_vpp ? 1 : 0, c->has_bgra_img_fmt ? 1 : 0,
					c->has_sse41 ? 1 : 0);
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

static void
vpp_session_destroy(struct vaapi_session *s)
{
	if (s == NULL || s->owner == NULL || s->owner->va_dpy == NULL)
		return;
	VADisplay dpy = s->owner->va_dpy;
	if (s->vpp_dl_img_valid) {
		vaDestroyImage(dpy, s->vpp_dl_img.image_id);
		memset(&s->vpp_dl_img, 0, sizeof(s->vpp_dl_img));
		s->vpp_dl_img_valid = false;
	}
	if (s->vpp_ctx != VA_INVALID_ID) {
		vaDestroyContext(dpy, s->vpp_ctx);
		s->vpp_ctx = VA_INVALID_ID;
	}
	for (uint32_t i = 0; i < VAAPI_VPP_SLOTS; i++) {
		if (s->vpp_surfs[i] != VA_INVALID_SURFACE) {
			vaDestroySurfaces(dpy, &s->vpp_surfs[i], 1);
			s->vpp_surfs[i] = VA_INVALID_SURFACE;
		}
		s->vpp_exported[i] = false;
	}
	if (s->vpp_cfg != VA_INVALID_ID) {
		vaDestroyConfig(dpy, s->vpp_cfg);
		s->vpp_cfg = VA_INVALID_ID;
	}
	s->vpp_w = 0;
	s->vpp_h = 0;
	s->vpp_ready = false;
}

static bool
vpp_session_ensure(struct vaapi_session *s, uint32_t w, uint32_t h)
{
	if (s->vpp_failed || s->owner == NULL || !s->owner->has_vpp ||
	    s->owner->va_dpy == NULL)
		return false;
	if (s->vpp_ready && s->vpp_w == w && s->vpp_h == h)
		return true;

	vpp_session_destroy(s);
	VADisplay dpy = s->owner->va_dpy;

	if (vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc,
	    NULL, 0, &s->vpp_cfg) != VA_STATUS_SUCCESS) {
		s->vpp_cfg = VA_INVALID_ID;
		s->vpp_failed = true;
		return false;
	}

	VASurfaceAttrib attr;
	memset(&attr, 0, sizeof(attr));
	attr.type = VASurfaceAttribPixelFormat;
	attr.flags = VA_SURFACE_ATTRIB_SETTABLE;
	attr.value.type = VAGenericValueTypeInteger;
	attr.value.value.i = VA_FOURCC_BGRA;

	if (vaCreateSurfaces(dpy, VA_RT_FORMAT_RGB32, w, h,
	    s->vpp_surfs, VAAPI_VPP_SLOTS, &attr, 1) != VA_STATUS_SUCCESS) {
		for (uint32_t i = 0; i < VAAPI_VPP_SLOTS; i++)
			s->vpp_surfs[i] = VA_INVALID_SURFACE;
		vpp_session_destroy(s);
		s->vpp_failed = true;
		return false;
	}

	if (vaCreateContext(dpy, s->vpp_cfg, (int)w, (int)h, VA_PROGRESSIVE,
	    s->vpp_surfs, VAAPI_VPP_SLOTS, &s->vpp_ctx) != VA_STATUS_SUCCESS) {
		s->vpp_ctx = VA_INVALID_ID;
		vpp_session_destroy(s);
		s->vpp_failed = true;
		return false;
	}

	if (++s->vpp_generation == 0)
		s->vpp_generation = 1U;
	s->vpp_w = w;
	s->vpp_h = h;
	s->vpp_next_slot = 0;
	s->vpp_ready = true;
	s->vpp_dmabuf_failed = false;
	return true;
}

static bool
vpp_convert_nv12_to_bgra(struct vaapi_session *s, const AVFrame *hw_frame,
	uint32_t *out_slot)
{
	uint32_t w = (uint32_t)hw_frame->width;
	uint32_t h = (uint32_t)hw_frame->height;
	if (!vpp_session_ensure(s, w, h))
		return false;

	VADisplay dpy = s->owner->va_dpy;
	VASurfaceID src_surf = (VASurfaceID)(uintptr_t)hw_frame->data[3];
	if (src_surf == VA_INVALID_SURFACE)
		return false;

	uint32_t slot = s->vpp_next_slot % VAAPI_VPP_SLOTS;
	VASurfaceID dst_surf = s->vpp_surfs[slot];

	VARectangle rect;
	rect.x = 0;
	rect.y = 0;
	rect.width = (uint16_t)w;
	rect.height = (uint16_t)h;

	VAProcPipelineParameterBuffer param;
	memset(&param, 0, sizeof(param));
	param.surface = src_surf;
	param.surface_region = &rect;
	param.output_region = &rect;
	param.output_background_color = 0x00000000U;
	param.surface_color_standard = (w >= 1280U || h >= 720U)
		? VAProcColorStandardBT709 : VAProcColorStandardBT601;
	param.output_color_standard = VAProcColorStandardNone;
	param.filter_flags = VA_FILTER_SCALING_FAST;

	VABufferID param_buf = VA_INVALID_ID;
	if (vaCreateBuffer(dpy, s->vpp_ctx, VAProcPipelineParameterBufferType,
	    sizeof(param), 1, &param, &param_buf) != VA_STATUS_SUCCESS)
		return false;

	VAStatus st = vaBeginPicture(dpy, s->vpp_ctx, dst_surf);
	if (st == VA_STATUS_SUCCESS) {
		st = vaRenderPicture(dpy, s->vpp_ctx, &param_buf, 1);
		VAStatus end_st = vaEndPicture(dpy, s->vpp_ctx);
		if (st == VA_STATUS_SUCCESS)
			st = end_st;
	}
	vaDestroyBuffer(dpy, param_buf);

	if (st != VA_STATUS_SUCCESS)
		return false;

	if (vaSyncSurface(dpy, dst_surf) != VA_STATUS_SUCCESS)
		return false;

	s->vpp_next_slot = (slot + 1U) % VAAPI_VPP_SLOTS;
	*out_slot = slot;
	return true;
}

static bool
vpp_export_dmabuf(struct vaapi_session *s, uint32_t slot,
	struct venus_vaapi_frame_info *out_info)
{
	if (s->vpp_dmabuf_failed || slot >= VAAPI_VPP_SLOTS)
		return false;

	if (s->vpp_exported[slot]) {
		out_info->frame_flags |= VENUS_VAAPI_FRAME_FLAG_DMABUF;
		out_info->export_dmabuf_fd = -1;
		out_info->export_slot = slot;
		out_info->export_generation = s->vpp_generation;
		return true;
	}

	VADisplay dpy = s->owner->va_dpy;
	VASurfaceID surf = s->vpp_surfs[slot];
	VADRMPRIMESurfaceDescriptor desc;
	memset(&desc, 0, sizeof(desc));
	for (uint32_t i = 0; i < 4; i++)
		desc.objects[i].fd = -1;

	VAStatus st = vaExportSurfaceHandle(dpy, surf,
		VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
		VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
		&desc);
	if (st != VA_STATUS_SUCCESS) {
		memset(&desc, 0, sizeof(desc));
		for (uint32_t i = 0; i < 4; i++)
			desc.objects[i].fd = -1;
		st = vaExportSurfaceHandle(dpy, surf,
			VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
			VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
			&desc);
	}
	if (st != VA_STATUS_SUCCESS) {
		s->vpp_dmabuf_failed = true;
		return false;
	}

	if (desc.num_objects != 1U || desc.num_layers != 1U ||
	    desc.layers[0].num_planes != 1U ||
	    desc.layers[0].object_index[0] != 0U ||
	    desc.objects[0].fd < 0 ||
	    desc.layers[0].pitch[0] < s->vpp_w * 4U) {
		for (uint32_t i = 0; i < desc.num_objects && i < 4U; i++) {
			if (desc.objects[i].fd >= 0)
				close(desc.objects[i].fd);
		}
		s->vpp_dmabuf_failed = true;
		return false;
	}

	s->vpp_exported[slot] = true;
	out_info->frame_flags |= VENUS_VAAPI_FRAME_FLAG_DMABUF;
	out_info->export_dmabuf_fd = desc.objects[0].fd;
	out_info->export_slot = slot;
	out_info->export_generation = s->vpp_generation;
	out_info->export_pitch = desc.layers[0].pitch[0];
	out_info->export_offset = desc.layers[0].offset[0];
	out_info->export_drm_fourcc = desc.layers[0].drm_format;
	out_info->export_size = desc.objects[0].size;
	out_info->export_modifier = desc.objects[0].drm_format_modifier;
	return true;
}

static bool
vpp_download_bgra_to_shm(struct vaapi_session *s, uint32_t slot,
	uint8_t *out_buf, size_t out_buf_size,
	struct venus_vaapi_frame_info *out_info)
{
	uint32_t w = s->vpp_w;
	uint32_t h = s->vpp_h;
	uint32_t dst_stride = w * 4U;
	uint64_t total = (uint64_t)dst_stride * (uint64_t)h;
	if (out_buf == NULL || total > out_buf_size || total > UINT32_MAX)
		return false;

	VADisplay dpy = s->owner->va_dpy;
	VASurfaceID surf = s->vpp_surfs[slot];

	/* Fast path A: vaDeriveImage + SSE4.1 MOVNTDQA WC readback */
	VAImage derived;
	memset(&derived, 0, sizeof(derived));
	if (vaDeriveImage(dpy, surf, &derived) == VA_STATUS_SUCCESS) {
		if (derived.format.fourcc == VA_FOURCC_BGRA &&
		    derived.num_planes >= 1 && derived.pitches[0] >= dst_stride) {
			void *mapped = NULL;
			if (vaMapBuffer(dpy, derived.buf, &mapped) == VA_STATUS_SUCCESS &&
			    mapped != NULL) {
				const uint8_t *src = (const uint8_t *)mapped + derived.offsets[0];
				copy_from_wc_rows(s->owner, out_buf, dst_stride,
					src, derived.pitches[0], dst_stride, h);
				vaUnmapBuffer(dpy, derived.buf);
				vaDestroyImage(dpy, derived.image_id);
				out_info->width = w;
				out_info->height = h;
				out_info->stride = dst_stride;
				out_info->uv_offset = 0;
				out_info->uv_stride = 0;
				out_info->out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
				out_info->frame_bytes = (uint32_t)total;
				return true;
			}
		}
		vaDestroyImage(dpy, derived.image_id);
	}

	/* Fast path B: cached vaCreateImage + vaGetImage + MOVNTDQA */
	if (!s->vpp_dl_img_valid && s->owner->has_bgra_img_fmt) {
		VAImageFormat fmt = s->owner->bgra_img_fmt;
		if (vaCreateImage(dpy, &fmt, (int)w, (int)h, &s->vpp_dl_img) == VA_STATUS_SUCCESS)
			s->vpp_dl_img_valid = true;
	}
	if (s->vpp_dl_img_valid && s->vpp_dl_img.pitches[0] >= dst_stride) {
		if (vaGetImage(dpy, surf, 0, 0, w, h, s->vpp_dl_img.image_id) == VA_STATUS_SUCCESS) {
			void *mapped = NULL;
			if (vaMapBuffer(dpy, s->vpp_dl_img.buf, &mapped) == VA_STATUS_SUCCESS &&
			    mapped != NULL) {
				const uint8_t *src = (const uint8_t *)mapped + s->vpp_dl_img.offsets[0];
				copy_from_wc_rows(s->owner, out_buf, dst_stride,
					src, s->vpp_dl_img.pitches[0], dst_stride, h);
				vaUnmapBuffer(dpy, s->vpp_dl_img.buf);
				out_info->width = w;
				out_info->height = h;
				out_info->stride = dst_stride;
				out_info->uv_offset = 0;
				out_info->uv_stride = 0;
				out_info->out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
				out_info->frame_bytes = (uint32_t)total;
				return true;
			}
		}
	}

	return false;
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
	s->owner = c;
	s->vpp_cfg = VA_INVALID_ID;
	s->vpp_ctx = VA_INVALID_ID;
	for (uint32_t i = 0; i < VAAPI_VPP_SLOTS; i++)
		s->vpp_surfs[i] = VA_INVALID_SURFACE;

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
	if (out_buf == NULL || src->width <= 0 || src->height <= 0 ||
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
	out_info->export_dmabuf_fd = -1;

	if ((flags & VENUS_VIDEO_DECODE_FLAG_RESET) != 0) {
		avcodec_flush_buffers(s->avctx);
		s->eof_sent = false;
		out_info->decode_status = VENUS_VIDEO_STATUS_NEED_MORE_DATA;
		return 0;
	}

	bool want_scanout = (flags & VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT) != 0;
	if (out_buf == NULL && !want_scanout)
		return VENUS_ERR_INVALID;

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

	if (s->hw_frame->width <= 0 || s->hw_frame->height <= 0 ||
	    (uint32_t)s->hw_frame->width > VENUS_VIDEO_MAX_DIMENSION ||
	    (uint32_t)s->hw_frame->height > VENUS_VIDEO_MAX_DIMENSION)
		return VENUS_ERR_INVALID;

	/* Fast hardware VA-API VPP path: GPU NV12 -> BGRA32 (zero CPU sws_scale!) */
	if (s->hw_frame->format == AV_PIX_FMT_VAAPI &&
	    out_pixfmt == VENUS_VIDEO_PIXFMT_BGRA32 &&
	    s->owner != NULL && s->owner->has_vpp) {
		uint32_t vpp_slot = 0;
		if (vpp_convert_nv12_to_bgra(s, s->hw_frame, &vpp_slot)) {
			out_info->frame_flags |= VENUS_VAAPI_FRAME_FLAG_VPP;
			bool dmabuf_ok = false;
			if (want_scanout)
				dmabuf_ok = vpp_export_dmabuf(s, vpp_slot, out_info);

			if (out_buf == NULL) {
				if (!dmabuf_ok)
					return VENUS_ERR_NOTSUP;
				out_info->width = (uint32_t)s->hw_frame->width;
				out_info->height = (uint32_t)s->hw_frame->height;
				out_info->stride = out_info->width * 4U;
				out_info->out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
				out_info->frame_bytes = 0;
				out_info->decode_status = VENUS_VIDEO_STATUS_FRAME_READY;
				out_info->pts = (s->hw_frame->best_effort_timestamp != AV_NOPTS_VALUE)
					? s->hw_frame->best_effort_timestamp : pts;
				out_info->interlaced = (s->hw_frame->flags & AV_FRAME_FLAG_INTERLACED) ? 1U : 0U;
				return 0;
			}

			if (vpp_download_bgra_to_shm(s, vpp_slot, out_buf, out_buf_size, out_info)) {
				out_info->decode_status = VENUS_VIDEO_STATUS_FRAME_READY;
				out_info->pts = (s->hw_frame->best_effort_timestamp != AV_NOPTS_VALUE)
					? s->hw_frame->best_effort_timestamp : pts;
				out_info->interlaced = (s->hw_frame->flags & AV_FRAME_FLAG_INTERLACED) ? 1U : 0U;
				return 0;
			}
			/* If SHM download failed (e.g. out_buf_size too small), close any newly exported fd */
			if (out_info->export_dmabuf_fd >= 0) {
				close(out_info->export_dmabuf_fd);
				out_info->export_dmabuf_fd = -1;
				s->vpp_exported[vpp_slot] = false;
			}
			out_info->frame_flags = 0;
		}
	}

	if (out_buf == NULL)
		return VENUS_ERR_NOTSUP;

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
	vpp_session_destroy(s);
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
