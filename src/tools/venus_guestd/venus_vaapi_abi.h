/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Narrow ABI between venus_guestd and libvenus_vaapi.so (runs strictly inside
 * the Linux guest microVM; never shipped on the RenkuOS host).
 */

#ifndef _RENKU_VENUS_VAAPI_ABI_H_
#define _RENKU_VENUS_VAAPI_ABI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VENUS_VAAPI_ABI_VERSION	2U

#define VENUS_VAAPI_FRAME_FLAG_DMABUF	(1U << 0) /* export_slot/generation valid; fd>=0 on first export */
#define VENUS_VAAPI_FRAME_FLAG_VPP	(1U << 1) /* converted on GPU via VAEntrypointVideoProc */

struct venus_vaapi_caps {
	uint32_t abi_version;
	uint32_t hw_backend;	/* 0 = SW test fallback, 1 = Linux VA-API */
	uint32_t codec_mask;	/* Bitmask of VENUS_VIDEO_CODEC_BIT(...) */
	uint32_t max_width;
	uint32_t max_height;
	uint32_t pixfmt_mask;
	char driver_name[40];
};

struct venus_vaapi_frame_info {
	uint32_t decode_status;	/* enum venus_video_decode_status */
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t uv_offset;
	uint32_t uv_stride;
	uint32_t out_pixfmt;
	uint32_t frame_bytes;
	int64_t pts;
	uint32_t interlaced;
	uint32_t frame_flags;	/* VENUS_VAAPI_FRAME_FLAG_* */
	/* Optional zero-copy DMA-BUF export for Mode-B KMS overlay (ping-pong slot 0/1).
	 * When (frame_flags & VENUS_VAAPI_FRAME_FLAG_DMABUF) != 0:
	 *  - export_dmabuf_fd >= 0 on first export for (export_slot, export_generation);
	 *    ownership of export_dmabuf_fd transfers to the caller (must import or close).
	 *  - export_dmabuf_fd == -1 on subsequent frames reusing the same BO slot. */
	int32_t export_dmabuf_fd;
	uint32_t export_slot;
	uint32_t export_generation;
	uint32_t export_pitch;
	uint32_t export_offset;
	uint32_t export_drm_fourcc;
	uint32_t export_size;
	uint64_t export_modifier;
};

typedef void *(*venus_vaapi_init_fn)(const char *drm_render_node,
	bool allow_sw_fallback, struct venus_vaapi_caps *out_caps);
typedef void (*venus_vaapi_shutdown_fn)(void *ctx);

typedef void *(*venus_vaapi_session_create_fn)(void *ctx, uint32_t codec,
	uint32_t width, uint32_t height, const uint8_t *extradata,
	uint32_t extradata_size, uint32_t *out_hw_active);

typedef int (*venus_vaapi_session_decode_fn)(void *ctx, void *sess,
	const uint8_t *pkt_data, uint32_t pkt_size, int64_t pts, uint32_t flags,
	uint32_t out_pixfmt, uint8_t *out_buf, size_t out_buf_size,
	struct venus_vaapi_frame_info *out_info);

typedef void (*venus_vaapi_session_destroy_fn)(void *ctx, void *sess);

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_VAAPI_ABI_H_ */
