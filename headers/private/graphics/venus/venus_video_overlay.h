/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Private handshake struct passed via media_decode_info::codec_data and
 * media_video_header::_reserved_[0..4] to coordinate Mode-B zero-readback
 * hardware video overlays between AVCodecDecoder and RenkuOS MediaPlayer.
 */

#ifndef _RENKU_VENUS_VIDEO_OVERLAY_H_
#define _RENKU_VENUS_VIDEO_OVERLAY_H_

#include <stdint.h>
#include <string.h>

#ifdef __HAIKU__
#include <SupportDefs.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __HAIKU__
typedef uint32 renku_overlay_u32_t;
#else
typedef uint32_t renku_overlay_u32_t;
#endif

#define RENKU_VIDEO_OVERLAY_MAGIC			0x52564F31U /* 'RVO1' */

/* Caller -> Decoder request flags */
#define RENKU_VIDEO_OVERLAY_REQ_EXPORT_SCANOUT	(1U << 0)
#define RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY	(1U << 1)

/* Decoder -> Caller result flags */
#define RENKU_VIDEO_OVERLAY_OUT_SKIPPED_CPU_COPY	(1U << 0)

/* Window 3D overlay flag matching VENUS_KMS_OVERLAY_SRC_SCANOUT_TOKEN */
#define RENKU_VIDEO_OVERLAY_FLAG_SCANOUT_TOKEN	(1U << 2)

struct renku_video_overlay_io {
	uint32_t magic;				/* Must equal RENKU_VIDEO_OVERLAY_MAGIC */
	uint32_t req_flags;			/* RENKU_VIDEO_OVERLAY_REQ_* */
	uint32_t out_scanout_token;	/* >0 when Mode-B scanout token is exported */
	uint32_t out_src_width;		/* Decoded video width in pixels */
	uint32_t out_src_height;	/* Decoded video height in pixels */
	uint32_t out_flags;			/* RENKU_VIDEO_OVERLAY_OUT_* */
};
#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(struct renku_video_overlay_io) == 24,
	"renku_video_overlay_io size mismatch");
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) \
	&& __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct renku_video_overlay_io) == 24,
	"renku_video_overlay_io size mismatch");
#else
typedef char renku_video_overlay_io_size_check[
	sizeof(struct renku_video_overlay_io) == 24 ? 1 : -1];
#endif

static inline void
renku_video_overlay_pack_reserved(renku_overlay_u32_t reserved[8],
	const struct renku_video_overlay_io* io)
{
	if (reserved == NULL)
		return;
	if (io != NULL && io->magic == RENKU_VIDEO_OVERLAY_MAGIC
		&& io->out_scanout_token != 0) {
		reserved[0] = (renku_overlay_u32_t)RENKU_VIDEO_OVERLAY_MAGIC;
		reserved[1] = (renku_overlay_u32_t)io->out_scanout_token;
		reserved[2] = (renku_overlay_u32_t)io->out_src_width;
		reserved[3] = (renku_overlay_u32_t)io->out_src_height;
		reserved[4] = (renku_overlay_u32_t)io->out_flags;
	} else {
		reserved[0] = 0;
		reserved[1] = 0;
		reserved[2] = 0;
		reserved[3] = 0;
		reserved[4] = 0;
	}
}

static inline int
renku_video_overlay_unpack_reserved(const renku_overlay_u32_t reserved[8],
	struct renku_video_overlay_io* out_io)
{
	if (reserved == NULL || out_io == NULL)
		return 0;
	if ((uint32_t)reserved[0] != RENKU_VIDEO_OVERLAY_MAGIC
		|| reserved[1] == 0) {
		return 0;
	}
	memset(out_io, 0, sizeof(*out_io));
	out_io->magic = RENKU_VIDEO_OVERLAY_MAGIC;
	out_io->out_scanout_token = (uint32_t)reserved[1];
	out_io->out_src_width = (uint32_t)reserved[2];
	out_io->out_src_height = (uint32_t)reserved[3];
	out_io->out_flags = (uint32_t)reserved[4];
	return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_VIDEO_OVERLAY_H_ */
