/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Guest-side hardware video decode dispatcher for venus_guestd.
 * Loads libvenus_vaapi.so dynamically via dlopen() so venus_guestd itself
 * remains zero-external-dep, enforces strict per-channel session isolation
 * and SHM bounds validation, and supports optional Mode-B zero-readback
 * scanout token export directly into the KMS compositor.
 */

#ifndef _RENKU_VENUS_GUESTD_VIDEO_H_
#define _RENKU_VENUS_GUESTD_VIDEO_H_

#include "venus_vaapi_abi.h"

#define GUESTD_MAX_VIDEO_SESSIONS	16U
#define GUESTD_MAX_VIDEO_PER_CHAN	4U

struct guest_video_session {
	bool in_use;
	uint32_t session_id;
	uint32_t owner_ch;
	uint32_t codec;
	uint32_t default_pixfmt;
	uint32_t hw_active;
	void *impl;
	/* Optional Mode-B scanout export state (synchronized via g->vk_lock) */
	uint32_t scanout_token;
	uint32_t scanout_w;
	uint32_t scanout_h;
	uint32_t scanout_stride;
	VkBuffer scanout_vk_buf;
	VkDeviceMemory scanout_vk_mem;
	void *scanout_vk_ptr;
	VkImage scanout_vk_img;
	VkDeviceMemory scanout_vk_img_mem;
};

struct guest_video_state {
	bool initialized;
	void *dl;
	void *ctx;
	struct venus_vaapi_caps caps;
	venus_vaapi_init_fn init;
	venus_vaapi_shutdown_fn shutdown;
	venus_vaapi_session_create_fn session_create;
	venus_vaapi_session_decode_fn session_decode;
	venus_vaapi_session_destroy_fn session_destroy;
	uint32_t next_session_id;
	struct guest_video_session sessions[GUESTD_MAX_VIDEO_SESSIONS];
};

static bool
guestd_video_token_in_use(struct guestd_state *g, uint32_t tok)
{
	/* Caller holds g->vk_lock. */
	if (g->video == NULL || tok == 0)
		return false;
	for (size_t i = 0; i < GUESTD_MAX_VIDEO_SESSIONS; i++) {
		if (g->video->sessions[i].scanout_token == tok)
			return true;
	}
	return false;
}

static bool
guestd_video_init(struct guestd_state *g)
{
	if (g->video == NULL) {
		g->video = calloc(1, sizeof(*g->video));
		if (g->video == NULL)
			return false;
	}
	struct guest_video_state *v = g->video;
	if (v->initialized)
		return v->ctx != NULL;
	v->initialized = true;

	const char *env_lib = getenv("VENUS_VAAPI_HELPER");
	const char *candidates[4] = {
		env_lib,
		"/usr/lib/x86_64-linux-gnu/libvenus_vaapi.so",
		"/lib/libvenus_vaapi.so",
		"libvenus_vaapi.so",
	};
	for (size_t i = 0; i < 4; i++) {
		if (candidates[i] == NULL || candidates[i][0] == '\0')
			continue;
		v->dl = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
		if (v->dl != NULL)
			break;
	}
	if (v->dl == NULL)
		return false;

	*(void **)(&v->init) = dlsym(v->dl, "venus_vaapi_init");
	*(void **)(&v->shutdown) = dlsym(v->dl, "venus_vaapi_shutdown");
	*(void **)(&v->session_create) = dlsym(v->dl, "venus_vaapi_session_create");
	*(void **)(&v->session_decode) = dlsym(v->dl, "venus_vaapi_session_decode");
	*(void **)(&v->session_destroy) = dlsym(v->dl, "venus_vaapi_session_destroy");

	if (v->init == NULL || v->shutdown == NULL || v->session_create == NULL ||
	    v->session_decode == NULL || v->session_destroy == NULL) {
		dlclose(v->dl);
		v->dl = NULL;
		return false;
	}

	const char *sw_env = getenv("VENUS_VIDEO_ALLOW_SW_TEST");
	bool allow_sw = g->loopback && (sw_env != NULL && strcmp(sw_env, "1") == 0);
	v->ctx = v->init("/dev/dri/renderD128", allow_sw, &v->caps);
	if (v->ctx == NULL || v->caps.abi_version != VENUS_VAAPI_ABI_VERSION) {
		if (v->ctx != NULL) {
			v->shutdown(v->ctx);
			v->ctx = NULL;
		}
		dlclose(v->dl);
		v->dl = NULL;
		return false;
	}
	if (v->caps.hw_backend != 0)
		g->vk_has_video_decode = true;
	fprintf(stderr, "venus_guestd: video bridge active (backend=%u driver='%s' codecs=0x%x)\n",
		v->caps.hw_backend, v->caps.driver_name, v->caps.codec_mask);
	return true;
}

static void
guestd_video_release_scanout_vk(struct guestd_state *g,
	struct guest_video_session *s, bool clear_token)
{
	if (s == NULL)
		return;
	bool has_vk = (s->scanout_vk_buf != 0 || s->scanout_vk_mem != 0 ||
		s->scanout_vk_img != 0 || s->scanout_vk_img_mem != 0);
	if (!has_vk && !clear_token)
		return;

	guestd_kms_worker_wait_idle(g);
	pthread_mutex_lock(&g->vk_lock);
	if (clear_token)
		s->scanout_token = 0;
	s->scanout_w = 0;
	s->scanout_h = 0;
	s->scanout_stride = 0;
	if (g->vk_ready && has_vk) {
		(void)guestd_vk_drain_in_flight(g);
		if (s->scanout_vk_ptr != NULL && s->scanout_vk_mem != 0) {
			g->vk.UnmapMemory(g->vk_device, s->scanout_vk_mem);
			s->scanout_vk_ptr = NULL;
		}
		if (s->scanout_vk_buf != 0) {
			g->vk.DestroyBuffer(g->vk_device, s->scanout_vk_buf, NULL);
			s->scanout_vk_buf = 0;
		}
		if (s->scanout_vk_mem != 0) {
			g->vk.FreeMemory(g->vk_device, s->scanout_vk_mem, NULL);
			s->scanout_vk_mem = 0;
		}
		if (s->scanout_vk_img != 0) {
			g->vk.DestroyImage(g->vk_device, s->scanout_vk_img, NULL);
			s->scanout_vk_img = 0;
		}
		if (s->scanout_vk_img_mem != 0) {
			g->vk.FreeMemory(g->vk_device, s->scanout_vk_img_mem, NULL);
			s->scanout_vk_img_mem = 0;
		}
	}
	pthread_mutex_unlock(&g->vk_lock);
}

static bool
guestd_video_update_scanout_vk(struct guestd_state *g,
	struct guest_video_session *s, const uint8_t *bgra_src,
	uint32_t width, uint32_t height, uint32_t stride)
{
	if (!g->vk_ready || g->vk.CmdCopyBufferToImage == NULL ||
	    g->vk.CmdBlitImage == NULL || bgra_src == NULL ||
	    width == 0 || height == 0 || width > VENUS_VIDEO_MAX_DIMENSION ||
	    height > VENUS_VIDEO_MAX_DIMENSION || stride < width * 4U)
		return false;

	if (s->scanout_vk_buf == 0 || s->scanout_vk_img == 0 ||
	    s->scanout_w != width || s->scanout_h != height) {
		guestd_video_release_scanout_vk(g, s, false);

		struct vk_funcs *vk = &g->vk;
		VkImage vk_img = 0;
		VkDeviceMemory vk_img_mem = 0;
		VkBuffer vk_buf = 0;
		VkDeviceMemory vk_buf_mem = 0;
		void *vk_ptr = NULL;

		struct VkImageCreateInfo ici;
		memset(&ici, 0, sizeof(ici));
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = VK_FORMAT_B8G8R8A8_UNORM;
		ici.extent.width = width;
		ici.extent.height = height;
		ici.extent.depth = 1;
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (vk->CreateImage(g->vk_device, &ici, NULL, &vk_img) != VK_SUCCESS)
			goto fail;

		struct VkMemoryRequirements imr;
		vk->GetImageMemoryRequirements(g->vk_device, vk_img, &imr);
		uint32_t imt = vk_find_memory_type(&g->vk_mem_props, imr.memoryTypeBits,
			VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (imt == UINT32_MAX)
			imt = vk_find_memory_type(&g->vk_mem_props, imr.memoryTypeBits, 0);
		if (imt == UINT32_MAX)
			goto fail;

		struct VkMemoryAllocateInfo imai;
		memset(&imai, 0, sizeof(imai));
		imai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		imai.allocationSize = imr.size;
		imai.memoryTypeIndex = imt;
		if (vk->AllocateMemory(g->vk_device, &imai, NULL, &vk_img_mem) != VK_SUCCESS ||
		    vk->BindImageMemory(g->vk_device, vk_img, vk_img_mem, 0) != VK_SUCCESS)
			goto fail;

		VkDeviceSize compact = (VkDeviceSize)width * (VkDeviceSize)height * 4ULL;
		struct VkBufferCreateInfo bci;
		memset(&bci, 0, sizeof(bci));
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = compact;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		if (vk->CreateBuffer(g->vk_device, &bci, NULL, &vk_buf) != VK_SUCCESS)
			goto fail;

		struct VkMemoryRequirements bmr;
		vk->GetBufferMemoryRequirements(g->vk_device, vk_buf, &bmr);
		uint32_t bmt = vk_find_memory_type(&g->vk_mem_props, bmr.memoryTypeBits,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		if (bmt == UINT32_MAX)
			goto fail;

		struct VkMemoryAllocateInfo bmai;
		memset(&bmai, 0, sizeof(bmai));
		bmai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		bmai.allocationSize = bmr.size;
		bmai.memoryTypeIndex = bmt;
		if (vk->AllocateMemory(g->vk_device, &bmai, NULL, &vk_buf_mem) != VK_SUCCESS ||
		    vk->BindBufferMemory(g->vk_device, vk_buf, vk_buf_mem, 0) != VK_SUCCESS ||
		    vk->MapMemory(g->vk_device, vk_buf_mem, 0, compact, 0, &vk_ptr) != VK_SUCCESS)
			goto fail;

		pthread_mutex_lock(&g->vk_lock);
		if (s->scanout_token == 0)
			s->scanout_token = guestd_alloc_scanout_token(g);
		if (s->scanout_token == 0) {
			pthread_mutex_unlock(&g->vk_lock);
			goto fail;
		}
		s->scanout_vk_img = vk_img;
		s->scanout_vk_img_mem = vk_img_mem;
		s->scanout_vk_buf = vk_buf;
		s->scanout_vk_mem = vk_buf_mem;
		s->scanout_vk_ptr = vk_ptr;
		s->scanout_w = width;
		s->scanout_h = height;
		s->scanout_stride = width * 4U;
		pthread_mutex_unlock(&g->vk_lock);
		goto copy_pixels;

	fail:
		if (vk_ptr != NULL && vk_buf_mem != 0)
			vk->UnmapMemory(g->vk_device, vk_buf_mem);
		if (vk_buf != 0)
			vk->DestroyBuffer(g->vk_device, vk_buf, NULL);
		if (vk_buf_mem != 0)
			vk->FreeMemory(g->vk_device, vk_buf_mem, NULL);
		if (vk_img != 0)
			vk->DestroyImage(g->vk_device, vk_img, NULL);
		if (vk_img_mem != 0)
			vk->FreeMemory(g->vk_device, vk_img_mem, NULL);
		return false;
	}

copy_pixels:
	pthread_mutex_lock(&g->vk_lock);
	(void)guestd_vk_drain_in_flight(g);
	if (s->scanout_vk_ptr != NULL) {
		size_t rb = (size_t)width * 4U;
		uint8_t *dp = (uint8_t *)s->scanout_vk_ptr;
		for (uint32_t y = 0; y < height; y++)
			memcpy(dp + (size_t)y * rb, bgra_src + (size_t)y * stride, rb);
	}
	pthread_mutex_unlock(&g->vk_lock);
	return s->scanout_token != 0;
}

static bool
guestd_video_find_scanout(struct guestd_state *g, uint32_t scanout_token,
	VkBuffer *out_buf, VkImage *out_img, uint32_t *out_w, uint32_t *out_h,
	uint32_t *out_stride)
{
	/* Caller holds g->vk_lock. */
	if (g->video == NULL || scanout_token == 0)
		return false;
	for (size_t i = 0; i < GUESTD_MAX_VIDEO_SESSIONS; i++) {
		struct guest_video_session *s = &g->video->sessions[i];
		if (s->scanout_token == scanout_token &&
		    s->scanout_vk_buf != 0 && s->scanout_vk_img != 0 &&
		    s->scanout_w > 0 && s->scanout_h > 0) {
			*out_buf = s->scanout_vk_buf;
			*out_img = s->scanout_vk_img;
			*out_w = s->scanout_w;
			*out_h = s->scanout_h;
			*out_stride = s->scanout_stride;
			return true;
		}
	}
	return false;
}

static void
guestd_video_destroy_session_entry(struct guestd_state *g,
	struct guest_video_session *s)
{
	if (s == NULL || !s->in_use)
		return;
	guestd_video_release_scanout_vk(g, s, true);
	if (s->impl != NULL && g->video != NULL && g->video->session_destroy != NULL) {
		g->video->session_destroy(g->video->ctx, s->impl);
		s->impl = NULL;
	}
	s->in_use = false;
	s->session_id = 0;
	s->owner_ch = 0;
	s->codec = 0;
	s->default_pixfmt = 0;
	s->hw_active = 0;
}

static void
guestd_video_cleanup_channel(struct guestd_state *g, uint32_t ch)
{
	if (g->video == NULL)
		return;
	for (size_t i = 0; i < GUESTD_MAX_VIDEO_SESSIONS; i++) {
		struct guest_video_session *s = &g->video->sessions[i];
		if (s->in_use && s->owner_ch == ch)
			guestd_video_destroy_session_entry(g, s);
	}
}

static void
guestd_video_shutdown(struct guestd_state *g)
{
	if (g->video == NULL)
		return;
	for (size_t i = 0; i < GUESTD_MAX_VIDEO_SESSIONS; i++)
		guestd_video_destroy_session_entry(g, &g->video->sessions[i]);
	if (g->video->ctx != NULL && g->video->shutdown != NULL) {
		g->video->shutdown(g->video->ctx);
		g->video->ctx = NULL;
	}
	if (g->video->dl != NULL) {
		dlclose(g->video->dl);
		g->video->dl = NULL;
	}
	free(g->video);
	g->video = NULL;
}

static void
guestd_handle_video_query_caps(struct guestd_state *g,
	const struct venus_msg_header *req)
{
	struct venus_msg_header rsp_hdr;
	struct venus_rsp_video_query_caps rsp;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	memset(&rsp, 0, sizeof(rsp));
	rsp_hdr.opcode = VENUS_RSP_VIDEO_QUERY_CAPS;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;

	if (g->video != NULL && g->video->ctx != NULL) {
		rsp.hw_backend = g->video->caps.hw_backend;
		rsp.codec_mask = g->video->caps.codec_mask;
		rsp.max_width = g->video->caps.max_width;
		rsp.max_height = g->video->caps.max_height;
		rsp.pixfmt_mask = g->video->caps.pixfmt_mask;
		rsp.flags = g->vk_ready ? 1U : 0U;
		snprintf(rsp.driver_name, sizeof(rsp.driver_name), "%s",
			g->video->caps.driver_name);
	}
	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}

static void
guestd_handle_video_session_create(struct guestd_state *g,
	const struct venus_msg_header *req, const uint8_t *payload)
{
	struct venus_msg_header rsp_hdr;
	struct venus_rsp_video_session_create rsp;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	memset(&rsp, 0, sizeof(rsp));
	rsp_hdr.opcode = VENUS_RSP_VIDEO_SESSION_CREATE;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;

	if (req->payload_size < sizeof(struct venus_cmd_video_session_create)) {
		rsp_hdr.status = VENUS_ERR_INVALID;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}
	if (g->video == NULL || g->video->ctx == NULL) {
		rsp_hdr.status = VENUS_ERR_NOTSUP;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}

	struct venus_cmd_video_session_create cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	if (cmd.codec < VENUS_VIDEO_CODEC_H264 || cmd.codec > VENUS_VIDEO_CODEC_VC1 ||
	    cmd.width < 16U || cmd.height < 16U ||
	    cmd.width > VENUS_VIDEO_MAX_DIMENSION ||
	    cmd.height > VENUS_VIDEO_MAX_DIMENSION ||
	    (cmd.out_pixfmt != VENUS_VIDEO_PIXFMT_NV12 &&
	     cmd.out_pixfmt != VENUS_VIDEO_PIXFMT_BGRA32) ||
	    cmd.extradata_size > VENUS_VIDEO_MAX_EXTRADATA ||
	    cmd.flags != 0) {
		rsp_hdr.status = VENUS_ERR_INVALID;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}

	const uint8_t *extradata = NULL;
	if (cmd.extradata_size > 0) {
		if (!guestd_shm_range_valid_ch(g, g->active_ch,
		    cmd.extradata_shm_offset, cmd.extradata_size)) {
			rsp_hdr.status = VENUS_ERR_INVALID;
			guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
			return;
		}
		extradata = g->shm_base + cmd.extradata_shm_offset;
	}

	uint32_t chan_count = 0;
	struct guest_video_session *slot = NULL;
	for (size_t i = 0; i < GUESTD_MAX_VIDEO_SESSIONS; i++) {
		if (g->video->sessions[i].in_use) {
			if (g->video->sessions[i].owner_ch == g->active_ch)
				chan_count++;
		} else if (slot == NULL) {
			slot = &g->video->sessions[i];
		}
	}
	if (slot == NULL || chan_count >= GUESTD_MAX_VIDEO_PER_CHAN) {
		rsp_hdr.status = VENUS_ERR_NOBUFS;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}

	uint32_t hw_active = 0;
	void *impl = g->video->session_create(g->video->ctx, cmd.codec,
		cmd.width, cmd.height, extradata, cmd.extradata_size, &hw_active);
	if (impl == NULL) {
		rsp_hdr.status = VENUS_ERR_NOTSUP;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}

	if (++g->video->next_session_id == 0)
		g->video->next_session_id = 1U;

	memset(slot, 0, sizeof(*slot));
	slot->in_use = true;
	slot->session_id = g->video->next_session_id;
	slot->owner_ch = g->active_ch;
	slot->codec = cmd.codec;
	slot->default_pixfmt = cmd.out_pixfmt;
	slot->hw_active = hw_active;
	slot->impl = impl;

	rsp.session_id = slot->session_id;
	rsp.hw_active = hw_active;
	rsp.out_pixfmt = cmd.out_pixfmt;
	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}

static struct guest_video_session *
guestd_find_video_session(struct guestd_state *g, uint32_t session_id,
	int32_t *out_err)
{
	if (g->video == NULL || session_id == 0) {
		*out_err = VENUS_ERR_INVALID;
		return NULL;
	}
	for (size_t i = 0; i < GUESTD_MAX_VIDEO_SESSIONS; i++) {
		struct guest_video_session *s = &g->video->sessions[i];
		if (s->in_use && s->session_id == session_id) {
			if (s->owner_ch != g->active_ch) {
				*out_err = VENUS_ERR_PERM;
				return NULL;
			}
			*out_err = 0;
			return s;
		}
	}
	*out_err = VENUS_ERR_NOENT;
	return NULL;
}

static void
guestd_handle_video_decode(struct guestd_state *g,
	const struct venus_msg_header *req, const uint8_t *payload)
{
	struct venus_msg_header rsp_hdr;
	struct venus_rsp_video_decode rsp;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	memset(&rsp, 0, sizeof(rsp));
	rsp_hdr.opcode = VENUS_RSP_VIDEO_DECODE;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;

	if (req->payload_size < sizeof(struct venus_cmd_video_decode)) {
		rsp_hdr.status = VENUS_ERR_INVALID;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}
	struct venus_cmd_video_decode cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	const uint32_t allowed_flags = VENUS_VIDEO_DECODE_FLAG_FLUSH
		| VENUS_VIDEO_DECODE_FLAG_RESET
		| VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT;
	if ((cmd.flags & ~allowed_flags) != 0 ||
	    cmd.bitstream_size > VENUS_VIDEO_MAX_PACKET_SIZE) {
		rsp_hdr.status = VENUS_ERR_INVALID;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}

	int32_t find_err = 0;
	struct guest_video_session *s = guestd_find_video_session(g,
		cmd.session_id, &find_err);
	if (s == NULL) {
		rsp_hdr.status = find_err;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}

	uint32_t pixfmt = (cmd.out_pixfmt != 0) ? cmd.out_pixfmt : s->default_pixfmt;
	if (pixfmt != VENUS_VIDEO_PIXFMT_NV12 && pixfmt != VENUS_VIDEO_PIXFMT_BGRA32) {
		rsp_hdr.status = VENUS_ERR_INVALID;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}
	bool want_scanout = (cmd.flags & VENUS_VIDEO_DECODE_FLAG_EXPORT_SCANOUT) != 0;
	if (want_scanout)
		pixfmt = VENUS_VIDEO_PIXFMT_BGRA32;

	const uint8_t *pkt_ptr = NULL;
	if (cmd.bitstream_size > 0) {
		if (!guestd_shm_range_valid_ch(g, g->active_ch,
		    cmd.bitstream_shm_offset, cmd.bitstream_size)) {
			rsp_hdr.status = VENUS_ERR_INVALID;
			guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
			return;
		}
		pkt_ptr = g->shm_base + cmd.bitstream_shm_offset;
	}

	uint8_t *out_ptr = NULL;
	size_t out_cap = 0;
	if ((cmd.flags & VENUS_VIDEO_DECODE_FLAG_RESET) == 0) {
		if (cmd.out_shm_size == 0 ||
		    !guestd_shm_range_valid_ch(g, g->active_ch,
		        cmd.out_shm_offset, cmd.out_shm_size)) {
			rsp_hdr.status = VENUS_ERR_INVALID;
			guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
			return;
		}
		out_ptr = g->shm_base + cmd.out_shm_offset;
		out_cap = (size_t)cmd.out_shm_size;
	}

	struct venus_vaapi_frame_info info;
	memset(&info, 0, sizeof(info));
	int rc = g->video->session_decode(g->video->ctx, s->impl, pkt_ptr,
		cmd.bitstream_size, cmd.pts, cmd.flags, pixfmt, out_ptr, out_cap, &info);
	if (rc != 0) {
		rsp_hdr.status = rc;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
	}

	rsp.decode_status = info.decode_status;
	rsp.width = info.width;
	rsp.height = info.height;
	rsp.stride = info.stride;
	rsp.uv_offset = info.uv_offset;
	rsp.uv_stride = info.uv_stride;
	rsp.out_pixfmt = info.out_pixfmt;
	rsp.pts = info.pts;
	rsp.frame_bytes = info.frame_bytes;
	rsp.interlaced = info.interlaced;

	if (want_scanout && info.decode_status == VENUS_VIDEO_STATUS_FRAME_READY &&
	    info.out_pixfmt == VENUS_VIDEO_PIXFMT_BGRA32 && out_ptr != NULL) {
		if (guestd_video_update_scanout_vk(g, s, out_ptr,
		    info.width, info.height, info.stride))
			rsp.scanout_token = s->scanout_token;
	}

	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}

static void
guestd_handle_video_session_destroy(struct guestd_state *g,
	const struct venus_msg_header *req, const uint8_t *payload)
{
	if (req->payload_size < sizeof(struct venus_cmd_video_session_destroy)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct venus_cmd_video_session_destroy cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	int32_t find_err = 0;
	struct guest_video_session *s = guestd_find_video_session(g,
		cmd.session_id, &find_err);
	if (s == NULL) {
		send_generic_reply(g, req, find_err);
		return;
	}
	guestd_video_destroy_session_entry(g, s);
	send_generic_reply(g, req, VENUS_OK);
}

#endif /* _RENKU_VENUS_GUESTD_VIDEO_H_ */
