/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Guest-side hardware video decode dispatcher for venus_guestd.
 * Loads libvenus_vaapi.so dynamically via dlopen() so venus_guestd itself
 * remains zero-external-dep, enforces strict per-channel session isolation
 * and SHM bounds validation, and supports ping-pong Mode-B zero-readback
 * scanout token export (via zero-copy DMA-BUF VkImage import when available,
 * with staging fallback for software/llvmpipe TDD).
 */

#ifndef _RENKU_VENUS_GUESTD_VIDEO_H_
#define _RENKU_VENUS_GUESTD_VIDEO_H_

#include "venus_vaapi_abi.h"

#define GUESTD_MAX_VIDEO_SESSIONS	16U
#define GUESTD_MAX_VIDEO_PER_CHAN	4U
#define GUESTD_VIDEO_SCANOUT_SLOTS	2U

struct guest_video_scanout_slot {
	uint32_t token;
	uint32_t generation;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	bool is_dmabuf;
	VkBuffer vk_buf;
	VkDeviceMemory vk_buf_mem;
	void *vk_buf_ptr;
	VkImage vk_img;
	VkDeviceMemory vk_img_mem;
};

struct guest_video_session {
	bool in_use;
	uint32_t session_id;
	uint32_t owner_ch;
	uint32_t codec;
	uint32_t default_pixfmt;
	uint32_t hw_active;
	void *impl;
	uint32_t staging_next_slot;
	bool dmabuf_import_failed;
	struct guest_video_scanout_slot slots[GUESTD_VIDEO_SCANOUT_SLOTS];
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
		for (size_t j = 0; j < GUESTD_VIDEO_SCANOUT_SLOTS; j++) {
			if (g->video->sessions[i].slots[j].token == tok)
				return true;
		}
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
	fprintf(stderr, "venus_guestd: video bridge active (backend=%u driver='%s' codecs=0x%x drm_mod=%d)\n",
		v->caps.hw_backend, v->caps.driver_name, v->caps.codec_mask,
		g->vk_has_drm_modifier ? 1 : 0);
	return true;
}

static void
guestd_video_release_scanout_slot(struct guestd_state *g,
	struct guest_video_scanout_slot *sl, bool clear_token)
{
	if (sl == NULL)
		return;
	bool has_vk = (sl->vk_buf != 0 || sl->vk_buf_mem != 0 ||
		sl->vk_img != 0 || sl->vk_img_mem != 0);
	if (!has_vk && !clear_token)
		return;

	guestd_kms_worker_wait_idle(g);
	pthread_mutex_lock(&g->vk_lock);
	if (clear_token)
		sl->token = 0;
	sl->generation = 0;
	sl->width = 0;
	sl->height = 0;
	sl->stride = 0;
	sl->is_dmabuf = false;
	if (g->vk_ready && has_vk) {
		(void)guestd_vk_drain_in_flight(g);
		if (sl->vk_buf_ptr != NULL && sl->vk_buf_mem != 0) {
			g->vk.UnmapMemory(g->vk_device, sl->vk_buf_mem);
			sl->vk_buf_ptr = NULL;
		}
		if (sl->vk_buf != 0) {
			g->vk.DestroyBuffer(g->vk_device, sl->vk_buf, NULL);
			sl->vk_buf = 0;
		}
		if (sl->vk_buf_mem != 0) {
			g->vk.FreeMemory(g->vk_device, sl->vk_buf_mem, NULL);
			sl->vk_buf_mem = 0;
		}
		if (sl->vk_img != 0) {
			g->vk.DestroyImage(g->vk_device, sl->vk_img, NULL);
			sl->vk_img = 0;
		}
		if (sl->vk_img_mem != 0) {
			g->vk.FreeMemory(g->vk_device, sl->vk_img_mem, NULL);
			sl->vk_img_mem = 0;
		}
	}
	pthread_mutex_unlock(&g->vk_lock);
}

static void
guestd_video_release_all_scanouts(struct guestd_state *g,
	struct guest_video_session *s, bool clear_token)
{
	if (s == NULL)
		return;
	for (size_t i = 0; i < GUESTD_VIDEO_SCANOUT_SLOTS; i++)
		guestd_video_release_scanout_slot(g, &s->slots[i], clear_token);
}

static uint32_t
guestd_video_update_scanout_dmabuf(struct guestd_state *g,
	struct guest_video_session *s, struct venus_vaapi_frame_info *info)
{
	int fd = info->export_dmabuf_fd;
	info->export_dmabuf_fd = -1;

	if (s->dmabuf_import_failed || !g->vk_ready || !g->vk_has_drm_modifier ||
	    g->vk.GetMemoryFdPropertiesKHR == NULL || g->vk.CmdBlitImage == NULL ||
	    info->export_slot >= GUESTD_VIDEO_SCANOUT_SLOTS ||
	    info->width == 0 || info->height == 0 ||
	    info->width > VENUS_VIDEO_MAX_DIMENSION ||
	    info->height > VENUS_VIDEO_MAX_DIMENSION) {
		if (fd >= 0)
			close(fd);
		return 0;
	}

	struct guest_video_scanout_slot *sl = &s->slots[info->export_slot];

	/* Fast path: reuse already-imported DMA-BUF VkImage for this ping-pong slot */
	if (fd < 0) {
		if (sl->is_dmabuf && sl->token != 0 && sl->vk_img != 0 &&
		    sl->generation == info->export_generation &&
		    sl->width == info->width && sl->height == info->height)
			return sl->token;
		return 0;
	}

	/* First-time import for this (slot, generation): validate plane layout */
	uint64_t plane_bytes = (uint64_t)info->export_pitch * (uint64_t)info->height;
	if (info->export_pitch < info->width * 4U ||
	    plane_bytes > 256ULL * 1024ULL * 1024ULL ||
	    (info->export_size != 0 &&
	     ((uint64_t)info->export_offset > (uint64_t)info->export_size ||
	      plane_bytes > (uint64_t)info->export_size - (uint64_t)info->export_offset))) {
		close(fd);
		s->dmabuf_import_failed = true;
		return 0;
	}

	guestd_video_release_scanout_slot(g, sl, false);

	struct vk_funcs *vk = &g->vk;
	VkImage vk_img = 0;
	VkDeviceMemory vk_img_mem = 0;

	struct VkSubresourceLayout plane_layout;
	memset(&plane_layout, 0, sizeof(plane_layout));
	plane_layout.offset = info->export_offset;
	plane_layout.size = 0;
	plane_layout.rowPitch = info->export_pitch;

	struct VkImageDrmFormatModifierExplicitCreateInfoEXT mod_ci;
	memset(&mod_ci, 0, sizeof(mod_ci));
	mod_ci.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
	mod_ci.drmFormatModifier = info->export_modifier;
	mod_ci.drmFormatModifierPlaneCount = 1U;
	mod_ci.pPlaneLayouts = &plane_layout;

	struct VkExternalMemoryImageCreateInfo emi;
	memset(&emi, 0, sizeof(emi));
	emi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
	emi.pNext = &mod_ci;
	emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

	struct VkImageCreateInfo ici;
	memset(&ici, 0, sizeof(ici));
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.pNext = &emi;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_B8G8R8A8_UNORM;
	ici.extent.width = info->width;
	ici.extent.height = info->height;
	ici.extent.depth = 1;
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
	ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vk->CreateImage(g->vk_device, &ici, NULL, &vk_img) != VK_SUCCESS)
		goto fail;

	struct VkMemoryRequirements imr;
	memset(&imr, 0, sizeof(imr));
	vk->GetImageMemoryRequirements(g->vk_device, vk_img, &imr);

	struct VkMemoryFdPropertiesKHR fd_props;
	memset(&fd_props, 0, sizeof(fd_props));
	fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
	if (vk->GetMemoryFdPropertiesKHR(g->vk_device,
	    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fd_props) != VK_SUCCESS)
		goto fail;

	uint32_t combined_bits = imr.memoryTypeBits & fd_props.memoryTypeBits;
	uint32_t imt = vk_find_memory_type(&g->vk_mem_props, combined_bits,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (imt == UINT32_MAX)
		imt = vk_find_memory_type(&g->vk_mem_props, combined_bits, 0);
	if (imt == UINT32_MAX)
		goto fail;

	struct VkMemoryDedicatedAllocateInfo ded;
	memset(&ded, 0, sizeof(ded));
	ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
	ded.image = vk_img;

	struct VkImportMemoryFdInfoKHR imp;
	memset(&imp, 0, sizeof(imp));
	imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
	imp.pNext = &ded;
	imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
	imp.fd = fd;

	VkDeviceSize alloc_size = imr.size;
	if (info->export_size != 0 && (VkDeviceSize)info->export_size > alloc_size)
		alloc_size = (VkDeviceSize)info->export_size;

	struct VkMemoryAllocateInfo mai;
	memset(&mai, 0, sizeof(mai));
	mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	mai.pNext = &imp;
	mai.allocationSize = alloc_size;
	mai.memoryTypeIndex = imt;

	if (vk->AllocateMemory(g->vk_device, &mai, NULL, &vk_img_mem) != VK_SUCCESS)
		goto fail;
	/* Per Vulkan spec, successful AllocateMemory takes ownership of fd. */
	fd = -1;

	if (vk->BindImageMemory(g->vk_device, vk_img, vk_img_mem, 0) != VK_SUCCESS)
		goto fail;

	pthread_mutex_lock(&g->vk_lock);
	if (sl->token == 0)
		sl->token = guestd_alloc_scanout_token(g);
	if (sl->token == 0) {
		pthread_mutex_unlock(&g->vk_lock);
		goto fail;
	}
	sl->generation = info->export_generation;
	sl->width = info->width;
	sl->height = info->height;
	sl->stride = info->export_pitch;
	sl->is_dmabuf = true;
	sl->vk_img = vk_img;
	sl->vk_img_mem = vk_img_mem;
	uint32_t out_tok = sl->token;
	pthread_mutex_unlock(&g->vk_lock);
	return out_tok;

fail:
	if (fd >= 0)
		close(fd);
	if (vk_img != 0)
		vk->DestroyImage(g->vk_device, vk_img, NULL);
	if (vk_img_mem != 0)
		vk->FreeMemory(g->vk_device, vk_img_mem, NULL);
	s->dmabuf_import_failed = true;
	return 0;
}

static uint32_t
guestd_video_update_scanout_vk(struct guestd_state *g,
	struct guest_video_session *s, const uint8_t *bgra_src,
	uint32_t width, uint32_t height, uint32_t stride)
{
	if (!g->vk_ready || g->vk.CmdCopyBufferToImage == NULL ||
	    g->vk.CmdBlitImage == NULL || bgra_src == NULL ||
	    width == 0 || height == 0 || width > VENUS_VIDEO_MAX_DIMENSION ||
	    height > VENUS_VIDEO_MAX_DIMENSION || stride < width * 4U)
		return 0;

	uint32_t idx = s->staging_next_slot % GUESTD_VIDEO_SCANOUT_SLOTS;
	struct guest_video_scanout_slot *sl = &s->slots[idx];

	if (sl->is_dmabuf || sl->vk_buf == 0 || sl->vk_img == 0 ||
	    sl->width != width || sl->height != height) {
		guestd_video_release_scanout_slot(g, sl, false);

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
		if (sl->token == 0)
			sl->token = guestd_alloc_scanout_token(g);
		if (sl->token == 0) {
			pthread_mutex_unlock(&g->vk_lock);
			goto fail;
		}
		sl->is_dmabuf = false;
		sl->vk_img = vk_img;
		sl->vk_img_mem = vk_img_mem;
		sl->vk_buf = vk_buf;
		sl->vk_buf_mem = vk_buf_mem;
		sl->vk_buf_ptr = vk_ptr;
		sl->width = width;
		sl->height = height;
		sl->stride = width * 4U;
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
		return 0;
	}

copy_pixels:
	pthread_mutex_lock(&g->vk_lock);
	(void)guestd_vk_drain_in_flight(g);
	if (sl->vk_buf_ptr != NULL) {
		size_t rb = (size_t)width * 4U;
		uint8_t *dp = (uint8_t *)sl->vk_buf_ptr;
		for (uint32_t y = 0; y < height; y++)
			memcpy(dp + (size_t)y * rb, bgra_src + (size_t)y * stride, rb);
	}
	uint32_t out_tok = sl->token;
	pthread_mutex_unlock(&g->vk_lock);
	s->staging_next_slot = (idx + 1U) % GUESTD_VIDEO_SCANOUT_SLOTS;
	return out_tok;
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
		for (size_t j = 0; j < GUESTD_VIDEO_SCANOUT_SLOTS; j++) {
			struct guest_video_scanout_slot *sl = &s->slots[j];
			if (sl->token == scanout_token &&
			    sl->vk_img != 0 && sl->width > 0 && sl->height > 0 &&
			    (sl->is_dmabuf || sl->vk_buf != 0)) {
				*out_buf = sl->is_dmabuf ? 0 : sl->vk_buf;
				*out_img = sl->vk_img;
				*out_w = sl->width;
				*out_h = sl->height;
				*out_stride = sl->stride;
				return true;
			}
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
	guestd_video_release_all_scanouts(g, s, true);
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
	s->staging_next_slot = 0;
	s->dmabuf_import_failed = false;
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
		rsp.flags = (g->vk_ready ? 1U : 0U)
			| (g->vk_has_drm_modifier ? 2U : 0U);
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
		if (cmd.out_shm_size == 0) {
			/* Zero-SHM Mode-B decode is only valid with EXPORT_SCANOUT */
			if (!want_scanout || !g->vk_has_drm_modifier || s->dmabuf_import_failed) {
				rsp_hdr.status = want_scanout ? VENUS_ERR_NOTSUP : VENUS_ERR_INVALID;
				guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
				return;
			}
		} else {
			if (!guestd_shm_range_valid_ch(g, g->active_ch,
			    cmd.out_shm_offset, cmd.out_shm_size)) {
				rsp_hdr.status = VENUS_ERR_INVALID;
				guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
				return;
			}
			out_ptr = g->shm_base + cmd.out_shm_offset;
			out_cap = (size_t)cmd.out_shm_size;
		}
	}

	struct venus_vaapi_frame_info info;
	memset(&info, 0, sizeof(info));
	info.export_dmabuf_fd = -1;
	int rc = g->video->session_decode(g->video->ctx, s->impl, pkt_ptr,
		cmd.bitstream_size, cmd.pts, cmd.flags, pixfmt, out_ptr, out_cap, &info);
	if (rc != 0) {
		if (info.export_dmabuf_fd >= 0)
			close(info.export_dmabuf_fd);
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
	    info.out_pixfmt == VENUS_VIDEO_PIXFMT_BGRA32) {
		if ((info.frame_flags & VENUS_VAAPI_FRAME_FLAG_DMABUF) != 0)
			rsp.scanout_token = guestd_video_update_scanout_dmabuf(g, s, &info);
		if (rsp.scanout_token == 0 && out_ptr != NULL) {
			rsp.scanout_token = guestd_video_update_scanout_vk(g, s, out_ptr,
				info.width, info.height, info.stride);
		}
	}

	if (info.export_dmabuf_fd >= 0)
		close(info.export_dmabuf_fd);

	if (want_scanout && out_ptr == NULL &&
	    info.decode_status == VENUS_VIDEO_STATUS_FRAME_READY &&
	    rsp.scanout_token == 0) {
		/* Packet was already consumed; signal IO error so host disables zero-copy without re-feeding */
		rsp_hdr.status = VENUS_ERR_IO;
		guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
		return;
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
