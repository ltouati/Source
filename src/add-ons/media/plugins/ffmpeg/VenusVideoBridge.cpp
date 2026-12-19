/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "VenusVideoBridge.h"

#ifdef __x86_64__

#include <dlfcn.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <graphics/venus/venus_client.h>

namespace {

struct VenusVideoApi {
	void* dl;
	int (*connect)(const char*, const char*, struct venus_client**);
	void (*disconnect)(struct venus_client*);
	int (*ctx_create)(struct venus_client*, uint32_t, const char*, uint32_t*);
	int (*ctx_destroy)(struct venus_client*, uint32_t);
	int (*blob_create)(struct venus_client*, uint32_t, uint32_t, uint32_t,
		uint64_t, uint64_t, struct venus_blob*);
	int (*blob_destroy)(struct venus_client*, uint32_t, struct venus_blob*);
	int (*video_query_caps)(struct venus_client*,
		struct venus_rsp_video_query_caps*);
	int (*video_session_create)(struct venus_client*,
		const struct venus_cmd_video_session_create*,
		struct venus_rsp_video_session_create*);
	int (*video_decode)(struct venus_client*,
		const struct venus_cmd_video_decode*,
		struct venus_rsp_video_decode*);
	int (*video_session_destroy)(struct venus_client*, uint32_t);
	bool ready;
};

static const VenusVideoApi&
get_venus_video_api()
{
	static VenusVideoApi api = []() {
		VenusVideoApi a;
		memset(&a, 0, sizeof(a));
		a.dl = dlopen("libvenus_transport.so", RTLD_LAZY | RTLD_LOCAL);
		if (a.dl == NULL)
			return a;
		*(void**)(&a.connect) = dlsym(a.dl, "venus_client_connect");
		*(void**)(&a.disconnect) = dlsym(a.dl, "venus_client_disconnect");
		*(void**)(&a.ctx_create) = dlsym(a.dl, "venus_client_ctx_create");
		*(void**)(&a.ctx_destroy) = dlsym(a.dl, "venus_client_ctx_destroy");
		*(void**)(&a.blob_create) = dlsym(a.dl, "venus_client_blob_create");
		*(void**)(&a.blob_destroy) = dlsym(a.dl, "venus_client_blob_destroy");
		*(void**)(&a.video_query_caps)
			= dlsym(a.dl, "venus_client_video_query_caps");
		*(void**)(&a.video_session_create)
			= dlsym(a.dl, "venus_client_video_session_create");
		*(void**)(&a.video_decode) = dlsym(a.dl, "venus_client_video_decode");
		*(void**)(&a.video_session_destroy)
			= dlsym(a.dl, "venus_client_video_session_destroy");
		a.ready = (a.connect != NULL && a.disconnect != NULL
			&& a.ctx_create != NULL && a.ctx_destroy != NULL
			&& a.blob_create != NULL && a.blob_destroy != NULL
			&& a.video_query_caps != NULL && a.video_session_create != NULL
			&& a.video_decode != NULL && a.video_session_destroy != NULL);
		return a;
	}();
	return api;
}

static uint32_t
av_codec_to_venus(AVCodecID codecId)
{
	switch (codecId) {
		case AV_CODEC_ID_H264:       return VENUS_VIDEO_CODEC_H264;
		case AV_CODEC_ID_HEVC:       return VENUS_VIDEO_CODEC_HEVC;
		case AV_CODEC_ID_VP9:        return VENUS_VIDEO_CODEC_VP9;
		case AV_CODEC_ID_AV1:        return VENUS_VIDEO_CODEC_AV1;
		case AV_CODEC_ID_MPEG2VIDEO: return VENUS_VIDEO_CODEC_MPEG2;
		case AV_CODEC_ID_VC1:        return VENUS_VIDEO_CODEC_VC1;
		default:                     return 0;
	}
}

} // namespace

VenusVideoBridge::VenusVideoBridge()
	:
	fClient(NULL),
	fCtxId(0),
	fSessionId(0),
	fBitstreamBlob(NULL),
	fOutputBlob(NULL),
	fSupportsZeroCopyScanout(false)
{
	fDriverName[0] = '\0';
}

VenusVideoBridge::~VenusVideoBridge()
{
	const VenusVideoApi& api = get_venus_video_api();
	if (api.ready && fClient != NULL) {
		if (fSessionId != 0)
			api.video_session_destroy(fClient, fSessionId);
		if (fBitstreamBlob != NULL) {
			struct venus_blob* b = static_cast<struct venus_blob*>(fBitstreamBlob);
			if (b->resource_id != 0)
				api.blob_destroy(fClient, fCtxId, b);
			delete b;
		}
		if (fOutputBlob != NULL) {
			struct venus_blob* b = static_cast<struct venus_blob*>(fOutputBlob);
			if (b->resource_id != 0)
				api.blob_destroy(fClient, fCtxId, b);
			delete b;
		}
		if (fCtxId != 0)
			api.ctx_destroy(fClient, fCtxId);
		api.disconnect(fClient);
	}
}

/*static*/ VenusVideoBridge*
VenusVideoBridge::Create(AVCodecID codecId, int width, int height,
	const uint8_t* extradata, int extradataSize)
{
	const char* env = getenv("RENKU_VENUS_VIDEO");
	if (env != NULL && strcmp(env, "0") == 0)
		return NULL;
	const char* sw = getenv("LIBGL_ALWAYS_SOFTWARE");
	if (sw != NULL && strcmp(sw, "1") == 0)
		return NULL;

	uint32_t vcodec = av_codec_to_venus(codecId);
	if (vcodec == 0)
		return NULL;
	if (width < 16 || height < 16 || width > (int)VENUS_VIDEO_MAX_DIMENSION
		|| height > (int)VENUS_VIDEO_MAX_DIMENSION) {
		return NULL;
	}
	if (extradataSize < 0 || (uint32_t)extradataSize > VENUS_VIDEO_MAX_EXTRADATA)
		return NULL;

	const VenusVideoApi& api = get_venus_video_api();
	if (!api.ready)
		return NULL;

	struct venus_client* client = NULL;
	if (api.connect("/var/run/renku-venus.sock", "media_video", &client) != 0) {
		if (api.connect(VENUS_CTRL_DEFAULT_SOCKET, "media_video", &client) != 0)
			return NULL;
	}

	struct venus_rsp_video_query_caps caps;
	memset(&caps, 0, sizeof(caps));
	if (api.video_query_caps(client, &caps) != 0 || caps.hw_backend == 0
		|| (caps.codec_mask & VENUS_VIDEO_CODEC_BIT(vcodec)) == 0
		|| (uint32_t)width > caps.max_width
		|| (uint32_t)height > caps.max_height) {
		api.disconnect(client);
		return NULL;
	}

	VenusVideoBridge* bridge = new(std::nothrow) VenusVideoBridge();
	if (bridge == NULL) {
		api.disconnect(client);
		return NULL;
	}
	bridge->fClient = client;
	bridge->fSupportsZeroCopyScanout = ((caps.flags & 2U) != 0);
	snprintf(bridge->fDriverName, sizeof(bridge->fDriverName), "%s",
		caps.driver_name);

	if (api.ctx_create(client, VENUS_CAPSET_ID_VENUS, "media_video",
			&bridge->fCtxId) != 0) {
		delete bridge;
		return NULL;
	}

	size_t bsInit = 2U * 1024U * 1024U;
	if ((size_t)extradataSize > bsInit)
		bsInit = (size_t)extradataSize;
	// Allocate enough for BGRA32 output (aligned up, min 4 MiB, max 24 MiB)
	uint64_t outNeed = (uint64_t)width * (uint64_t)height * 4ULL;
	if (outNeed < 4ULL * 1024ULL * 1024ULL)
		outNeed = 4ULL * 1024ULL * 1024ULL;
	if (outNeed > 24ULL * 1024ULL * 1024ULL) {
		delete bridge;
		return NULL;
	}

	if (!bridge->_EnsureBitstreamCapacity(bsInit)
		|| !bridge->_EnsureOutputCapacity((size_t)outNeed)) {
		delete bridge;
		return NULL;
	}

	struct venus_blob* bsBlob
		= static_cast<struct venus_blob*>(bridge->fBitstreamBlob);
	struct venus_cmd_video_session_create cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.codec = vcodec;
	cmd.width = (uint32_t)width;
	cmd.height = (uint32_t)height;
	cmd.out_pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;
	if (extradata != NULL && extradataSize > 0) {
		memcpy(bsBlob->host_ptr, extradata, (size_t)extradataSize);
		cmd.extradata_shm_offset = bsBlob->shm_offset;
		cmd.extradata_size = (uint32_t)extradataSize;
	}

	struct venus_rsp_video_session_create rsp;
	memset(&rsp, 0, sizeof(rsp));
	if (api.video_session_create(client, &cmd, &rsp) != 0
		|| rsp.session_id == 0 || rsp.hw_active == 0) {
		delete bridge;
		return NULL;
	}

	bridge->fSessionId = rsp.session_id;
	fprintf(stderr, "AVCodecDecoder: Reverse Venus VA-API active (%s, %dx%d, dmabuf_zc=%d)\n",
		bridge->fDriverName, width, height,
		bridge->fSupportsZeroCopyScanout ? 1 : 0);
	return bridge;
}

bool
VenusVideoBridge::_EnsureBitstreamCapacity(size_t needed)
{
	if (needed == 0 || needed > VENUS_VIDEO_MAX_PACKET_SIZE)
		return false;
	struct venus_blob* b = static_cast<struct venus_blob*>(fBitstreamBlob);
	if (b != NULL && b->size >= needed && b->host_ptr != NULL)
		return true;

	const VenusVideoApi& api = get_venus_video_api();
	if (b != NULL) {
		if (b->resource_id != 0)
			api.blob_destroy(fClient, fCtxId, b);
		delete b;
		fBitstreamBlob = NULL;
	}
	b = new(std::nothrow) struct venus_blob;
	if (b == NULL)
		return false;
	memset(b, 0, sizeof(*b));
	size_t allocSize = (needed + 4095U) & ~(size_t)4095U;
	if (api.blob_create(fClient, fCtxId, VENUS_BLOB_MEM_GUEST,
			VENUS_BLOB_FLAG_MAPPABLE, 0, allocSize, b) != 0
		|| b->host_ptr == NULL) {
		delete b;
		return false;
	}
	fBitstreamBlob = b;
	return true;
}

bool
VenusVideoBridge::_EnsureOutputCapacity(size_t needed)
{
	if (needed == 0 || needed > 24U * 1024U * 1024U)
		return false;
	struct venus_blob* b = static_cast<struct venus_blob*>(fOutputBlob);
	if (b != NULL && b->size >= needed && b->host_ptr != NULL)
		return true;

	const VenusVideoApi& api = get_venus_video_api();
	if (b != NULL) {
		if (b->resource_id != 0)
			api.blob_destroy(fClient, fCtxId, b);
		delete b;
		fOutputBlob = NULL;
	}
	b = new(std::nothrow) struct venus_blob;
	if (b == NULL)
		return false;
	memset(b, 0, sizeof(*b));
	size_t allocSize = (needed + 4095U) & ~(size_t)4095U;
	if (api.blob_create(fClient, fCtxId, VENUS_BLOB_MEM_GUEST,
			VENUS_BLOB_FLAG_MAPPABLE, 0, allocSize, b) != 0
		|| b->host_ptr == NULL) {
		delete b;
		return false;
	}
	fOutputBlob = b;
	return true;
}

void
VenusVideoBridge::_FillAVFrame(AVFrame* outFrame, uint32 width, uint32 height,
	uint32 stride, uint32 uvOffset, uint32 uvStride, uint32 outPixfmt,
	int64_t pts, uint32 interlaced, bool zeroCopy) const
{
	av_frame_unref(outFrame);
	outFrame->width = (int)width;
	outFrame->height = (int)height;
	outFrame->pts = pts;
	outFrame->best_effort_timestamp = pts;
	outFrame->flags = (interlaced != 0) ? AV_FRAME_FLAG_INTERLACED : 0;

	if (zeroCopy) {
		outFrame->format = AV_PIX_FMT_BGRA;
		outFrame->data[0] = NULL;
		outFrame->linesize[0] = 0;
		return;
	}

	struct venus_blob* outBlob
		= static_cast<struct venus_blob*>(fOutputBlob);
	uint8_t* base = static_cast<uint8_t*>(outBlob->host_ptr);

	if (outPixfmt == VENUS_VIDEO_PIXFMT_BGRA32) {
		outFrame->format = AV_PIX_FMT_BGRA;
		outFrame->data[0] = base;
		outFrame->linesize[0] = (int)stride;
	} else {
		outFrame->format = AV_PIX_FMT_NV12;
		outFrame->data[0] = base;
		outFrame->linesize[0] = (int)stride;
		outFrame->data[1] = base + uvOffset;
		outFrame->linesize[1] = (int)uvStride;
	}
}

status_t
VenusVideoBridge::DecodePacket(const uint8_t* data, size_t size, int64_t pts,
	bool wantBgra32, bool exportScanout, bool skipCpuCopy, AVFrame* outFrame,
	bool* outFrameReady, uint32* outScanoutToken, bool* outSkippedCpuCopy)
{
	*outFrameReady = false;
	if (outScanoutToken != NULL)
		*outScanoutToken = 0;
	if (outSkippedCpuCopy != NULL)
		*outSkippedCpuCopy = false;
	if (fClient == NULL || fSessionId == 0 || outFrame == NULL)
		return B_NO_INIT;
	if (size > VENUS_VIDEO_MAX_PACKET_SIZE)
		return B_BAD_VALUE;

	if (size > 0 && !_EnsureBitstreamCapacity(size))
		return B_NO_MEMORY;

	struct venus_blob* bsBlob
		= static_cast<struct venus_blob*>(fBitstreamBlob);
	struct venus_blob* outBlob
		= static_cast<struct venus_blob*>(fOutputBlob);
	if (bsBlob == NULL || outBlob == NULL)
		return B_NO_MEMORY;

	if (data != NULL && size > 0)
		memcpy(bsBlob->host_ptr, data, size);

	bool doZeroCopy = exportScanout && skipCpuCopy && wantBgra32
		&& fSupportsZeroCopyScanout;

	struct venus_cmd_video_decode cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.session_id = fSessionId;
	cmd.flags = exportScanout ? VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT : 0;
	cmd.bitstream_shm_offset = bsBlob->shm_offset;
	cmd.bitstream_size = (uint32_t)size;
	cmd.out_pixfmt = (wantBgra32 || exportScanout)
		? VENUS_VIDEO_PIXFMT_BGRA32 : VENUS_VIDEO_PIXFMT_NV12;
	cmd.pts = pts;
	if (doZeroCopy) {
		cmd.out_shm_offset = 0;
		cmd.out_shm_size = 0;
	} else {
		cmd.out_shm_offset = outBlob->shm_offset;
		cmd.out_shm_size = outBlob->size;
	}

	struct venus_rsp_video_decode rsp;
	memset(&rsp, 0, sizeof(rsp));
	const VenusVideoApi& api = get_venus_video_api();
	int rc = api.video_decode(fClient, &cmd, &rsp);
	if (rc == VENUS_ERR_NOTSUP && doZeroCopy) {
		fSupportsZeroCopyScanout = false;
		doZeroCopy = false;
		cmd.out_shm_offset = outBlob->shm_offset;
		cmd.out_shm_size = outBlob->size;
		memset(&rsp, 0, sizeof(rsp));
		rc = api.video_decode(fClient, &cmd, &rsp);
	}
	if (rc != 0)
		return B_ERROR;

	if (rsp.decode_status == VENUS_VIDEO_STATUS_FRAME_READY) {
		if (rsp.width == 0 || rsp.height == 0)
			return B_ERROR;
		if (!doZeroCopy && rsp.frame_bytes > outBlob->size)
			return B_ERROR;
		if (doZeroCopy && rsp.scanout_token == 0)
			return B_ERROR;
		_FillAVFrame(outFrame, rsp.width, rsp.height, rsp.stride,
			rsp.uv_offset, rsp.uv_stride, rsp.out_pixfmt, rsp.pts,
			rsp.interlaced, doZeroCopy);
		*outFrameReady = true;
		if (outScanoutToken != NULL)
			*outScanoutToken = rsp.scanout_token;
		if (outSkippedCpuCopy != NULL)
			*outSkippedCpuCopy = doZeroCopy;
		return B_OK;
	}
	if (rsp.decode_status == VENUS_VIDEO_STATUS_EOF)
		return B_LAST_BUFFER_ERROR;

	return B_OK;
}

status_t
VenusVideoBridge::FlushDrain(bool wantBgra32, bool exportScanout,
	bool skipCpuCopy, AVFrame* outFrame, bool* outFrameReady,
	uint32* outScanoutToken, bool* outSkippedCpuCopy)
{
	*outFrameReady = false;
	if (outScanoutToken != NULL)
		*outScanoutToken = 0;
	if (outSkippedCpuCopy != NULL)
		*outSkippedCpuCopy = false;
	if (fClient == NULL || fSessionId == 0 || outFrame == NULL)
		return B_LAST_BUFFER_ERROR;
	struct venus_blob* outBlob
		= static_cast<struct venus_blob*>(fOutputBlob);
	if (outBlob == NULL)
		return B_LAST_BUFFER_ERROR;

	bool doZeroCopy = exportScanout && skipCpuCopy && wantBgra32
		&& fSupportsZeroCopyScanout;

	struct venus_cmd_video_decode cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.session_id = fSessionId;
	cmd.flags = VENUS_VIDEO_DECODE_FLAG_FLUSH
		| (exportScanout ? VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT : 0);
	cmd.out_pixfmt = (wantBgra32 || exportScanout)
		? VENUS_VIDEO_PIXFMT_BGRA32 : VENUS_VIDEO_PIXFMT_NV12;
	if (doZeroCopy) {
		cmd.out_shm_offset = 0;
		cmd.out_shm_size = 0;
	} else {
		cmd.out_shm_offset = outBlob->shm_offset;
		cmd.out_shm_size = outBlob->size;
	}

	struct venus_rsp_video_decode rsp;
	memset(&rsp, 0, sizeof(rsp));
	const VenusVideoApi& api = get_venus_video_api();
	int rc = api.video_decode(fClient, &cmd, &rsp);
	if (rc == VENUS_ERR_NOTSUP && doZeroCopy) {
		fSupportsZeroCopyScanout = false;
		doZeroCopy = false;
		cmd.out_shm_offset = outBlob->shm_offset;
		cmd.out_shm_size = outBlob->size;
		memset(&rsp, 0, sizeof(rsp));
		rc = api.video_decode(fClient, &cmd, &rsp);
	}
	if (rc != 0 || rsp.decode_status != VENUS_VIDEO_STATUS_FRAME_READY)
		return B_LAST_BUFFER_ERROR;

	if (rsp.width == 0 || rsp.height == 0)
		return B_LAST_BUFFER_ERROR;
	if (!doZeroCopy && rsp.frame_bytes > outBlob->size)
		return B_LAST_BUFFER_ERROR;
	if (doZeroCopy && rsp.scanout_token == 0)
		return B_LAST_BUFFER_ERROR;

	_FillAVFrame(outFrame, rsp.width, rsp.height, rsp.stride,
		rsp.uv_offset, rsp.uv_stride, rsp.out_pixfmt, rsp.pts, rsp.interlaced,
		doZeroCopy);
	*outFrameReady = true;
	if (outScanoutToken != NULL)
		*outScanoutToken = rsp.scanout_token;
	if (outSkippedCpuCopy != NULL)
		*outSkippedCpuCopy = doZeroCopy;
	return B_OK;
}

void
VenusVideoBridge::Reset()
{
	if (fClient == NULL || fSessionId == 0)
		return;
	struct venus_cmd_video_decode cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.session_id = fSessionId;
	cmd.flags = VENUS_VIDEO_DECODE_FLAG_RESET;

	struct venus_rsp_video_decode rsp;
	memset(&rsp, 0, sizeof(rsp));
	const VenusVideoApi& api = get_venus_video_api();
	(void)api.video_decode(fClient, &cmd, &rsp);
}

#else // !__x86_64__

VenusVideoBridge::VenusVideoBridge()
	:
	fClient(NULL),
	fCtxId(0),
	fSessionId(0),
	fBitstreamBlob(NULL),
	fOutputBlob(NULL),
	fSupportsZeroCopyScanout(false)
{
	fDriverName[0] = '\0';
}

VenusVideoBridge::~VenusVideoBridge() {}

/*static*/ VenusVideoBridge*
VenusVideoBridge::Create(AVCodecID, int, int, const uint8_t*, int)
{
	return NULL;
}

status_t
VenusVideoBridge::DecodePacket(const uint8_t*, size_t, int64_t, bool, bool,
	bool, AVFrame*, bool* outFrameReady, uint32* outScanoutToken,
	bool* outSkippedCpuCopy)
{
	*outFrameReady = false;
	if (outScanoutToken != NULL)
		*outScanoutToken = 0;
	if (outSkippedCpuCopy != NULL)
		*outSkippedCpuCopy = false;
	return B_NOT_SUPPORTED;
}

status_t
VenusVideoBridge::FlushDrain(bool, bool, bool, AVFrame*, bool* outFrameReady,
	uint32* outScanoutToken, bool* outSkippedCpuCopy)
{
	*outFrameReady = false;
	if (outScanoutToken != NULL)
		*outScanoutToken = 0;
	if (outSkippedCpuCopy != NULL)
		*outSkippedCpuCopy = false;
	return B_LAST_BUFFER_ERROR;
}

void
VenusVideoBridge::Reset() {}

#endif // __x86_64__
