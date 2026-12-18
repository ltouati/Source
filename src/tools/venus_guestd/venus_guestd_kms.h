/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Mode-B Single-GPU Zero-Copy KMS Display & VRAM Compositor for venus_guestd.
 *
 * Composites the RenkuOS app_server 2D desktop surface (dirty-rect uploaded
 * from BAR2 SHM) together with VRAM-resident 3D Vulkan swapchain overlays
 * directly on the GPU (zero PCIe readback of 3D swapchains), and scans out
 * via Linux DRM/KMS (or virtual Mode-B scanout when headless).
 */

#ifndef _VENUS_GUESTD_KMS_H_
#define _VENUS_GUESTD_KMS_H_

#include <graphics/venus/venus_kms_wire.h>

#ifndef VK_BUFFER_USAGE_TRANSFER_SRC_BIT
#define VK_BUFFER_USAGE_TRANSFER_SRC_BIT 0x00000001U
#endif

/* Minimal Vulkan blit structures (no external vulkan.h dependency) */
struct VkOffset3D_kms {
	int32_t x;
	int32_t y;
	int32_t z;
};

struct VkImageSubresourceLayers_kms {
	VkFlags aspectMask;
	uint32_t mipLevel;
	uint32_t baseArrayLayer;
	uint32_t layerCount;
};

struct VkImageBlit {
	struct VkImageSubresourceLayers_kms srcSubresource;
	struct VkOffset3D_kms srcOffsets[2];
	struct VkImageSubresourceLayers_kms dstSubresource;
	struct VkOffset3D_kms dstOffsets[2];
};

/* Minimal dynamic libdrm KMS ABI (loaded via dlopen("libdrm.so.2")) */
struct kms_drm_version {
	int version_major;
	int version_minor;
	int version_patchlevel;
	int name_len;
	char *name;
	int date_len;
	char *date;
	int desc_len;
	char *desc;
};

struct kms_drm_mode_info {
	uint32_t clock;
	uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
	uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
	uint32_t vrefresh;
	uint32_t flags;
	uint32_t type;
	char name[32];
};

struct kms_drm_res {
	int count_fbs;
	uint32_t *fbs;
	int count_crtcs;
	uint32_t *crtcs;
	int count_connectors;
	uint32_t *connectors;
	int count_encoders;
	uint32_t *encoders;
	uint32_t min_width, max_width;
	uint32_t min_height, max_height;
};

struct kms_drm_connector {
	uint32_t connector_id;
	uint32_t encoder_id;
	uint32_t connector_type;
	uint32_t connector_type_id;
	int connection; /* 1 = DRM_MODE_CONNECTED */
	uint32_t mmWidth, mmHeight;
	int subpixel;
	int count_modes;
	struct kms_drm_mode_info *modes;
	int count_props;
	uint32_t *props;
	uint64_t *prop_values;
	int count_encoders;
	uint32_t *encoders;
};

struct kms_state {
	bool initialized;
	bool suspended;
	bool drm_active;
	int drm_fd;
	void *drm_lib;

	struct venus_rsp_kms_get_config cfg;

	/* Hardware cursor state */
	bool cursor_visible;
	int32_t cursor_x;
	int32_t cursor_y;
	int32_t cursor_hot_x;
	int32_t cursor_hot_y;
	uint32_t cursor_w;
	uint32_t cursor_h;
	uint8_t cursor_pixels[VENUS_KMS_MAX_CURSOR_DIM * VENUS_KMS_MAX_CURSOR_DIM * 4U];

	/* Persistent GPU VRAM scanout target (zero-readback 2D + 3D composite) */
	VkImage scanout_img;
	VkDeviceMemory scanout_mem;
	uint32_t scanout_w;
	uint32_t scanout_h;
	bool scanout_initialized;

	/* Persistent HOST_CACHED staging buffer for dirty-rect 2D upload / test readback */
	VkBuffer stg_buf;
	VkDeviceMemory stg_mem;
	void *stg_ptr;
	VkDeviceSize stg_cap;
};

static const char *
kms_connector_type_name(uint32_t t)
{
	switch (t) {
		case 1: return "VGA";
		case 2: return "DVI-I";
		case 3: return "DVI-D";
		case 10: return "DP";
		case 11: return "HDMI-A";
		case 12: return "HDMI-B";
		case 14: return "eDP";
		case 15: return "Virtual";
		default: return "Display";
	}
}

static void
kms_populate_default_virtual_output(struct kms_state *k)
{
	static const struct {
		uint32_t w, h, hz, pclk;
		uint32_t pref;
	} kModes[] = {
		{ 1920, 1080, 60000, 148500, 1 },
		{ 1280,  720, 60000,  74250, 0 },
		{ 1024,  768, 60000,  65000, 0 },
		{  800,  600, 60000,  40000, 0 },
		{  640,  480, 60000,  25175, 0 },
	};

	memset(&k->cfg, 0, sizeof(k->cfg));
	k->cfg.output_count = 1;
	k->cfg.primary_output = 0;
	k->cfg.drm_active = 0;
	snprintf(k->cfg.driver_name, sizeof(k->cfg.driver_name), "virtual-kms");

	struct venus_kms_output_info *o = &k->cfg.outputs[0];
	o->output_id = 0;
	o->connector_id = 1;
	o->flags = VENUS_KMS_OUT_CONNECTED | VENUS_KMS_OUT_ACTIVE | VENUS_KMS_OUT_VIRTUAL;
	o->dpms_state = VENUS_KMS_DPMS_ON;
	o->phys_width_mm = 527;
	o->phys_height_mm = 296;
	o->scale_percent = 100;
	snprintf(o->name, sizeof(o->name), "Virtual-0");
	o->mode_count = (uint32_t)(sizeof(kModes) / sizeof(kModes[0]));
	for (uint32_t i = 0; i < o->mode_count; i++) {
		o->modes[i].width = kModes[i].w;
		o->modes[i].height = kModes[i].h;
		o->modes[i].refresh_mhz = kModes[i].hz;
		o->modes[i].pixel_clock_khz = kModes[i].pclk;
		o->modes[i].h_sync_start = (uint16_t)(kModes[i].w + 48);
		o->modes[i].h_sync_end = (uint16_t)(kModes[i].w + 80);
		o->modes[i].h_total = (uint16_t)(kModes[i].w + 160);
		o->modes[i].v_sync_start = (uint16_t)(kModes[i].h + 3);
		o->modes[i].v_sync_end = (uint16_t)(kModes[i].h + 8);
		o->modes[i].v_total = (uint16_t)(kModes[i].h + 30);
		o->modes[i].flags = kModes[i].pref;
	}
	o->current_mode = o->modes[0];
}

static void
guestd_kms_init(struct guestd_state *g)
{
	if (g->kms != NULL)
		return;
	struct kms_state *k = (struct kms_state *)calloc(1, sizeof(*k));
	if (k == NULL)
		return;
	k->drm_fd = -1;
	k->initialized = true;
	kms_populate_default_virtual_output(k);
	k->cfg.vram_composite_active = g->vk_ready ? 1U : 0U;

	/* Probe real Linux DRM/KMS via dlopen("libdrm.so.2") when available */
	void *lib = dlopen("libdrm.so.2", RTLD_LAZY | RTLD_LOCAL);
	if (lib != NULL) {
		struct kms_drm_version *(*fn_get_ver)(int) = NULL;
		void (*fn_free_ver)(struct kms_drm_version *) = NULL;
		struct kms_drm_res *(*fn_get_res)(int) = NULL;
		void (*fn_free_res)(struct kms_drm_res *) = NULL;
		struct kms_drm_connector *(*fn_get_conn)(int, uint32_t) = NULL;
		void (*fn_free_conn)(struct kms_drm_connector *) = NULL;

		*(void **)&fn_get_ver = dlsym(lib, "drmGetVersion");
		*(void **)&fn_free_ver = dlsym(lib, "drmFreeVersion");
		*(void **)&fn_get_res = dlsym(lib, "drmModeGetResources");
		*(void **)&fn_free_res = dlsym(lib, "drmModeFreeResources");
		*(void **)&fn_get_conn = dlsym(lib, "drmModeGetConnector");
		*(void **)&fn_free_conn = dlsym(lib, "drmModeFreeConnector");

		if (fn_get_res != NULL && fn_free_res != NULL &&
		    fn_get_conn != NULL && fn_free_conn != NULL) {
			for (int card = 0; card < 4; card++) {
				char devpath[32];
				snprintf(devpath, sizeof(devpath), "/dev/dri/card%d", card);
				int fd = open(devpath, O_RDWR | O_CLOEXEC);
				if (fd < 0)
					continue;
				struct kms_drm_res *res = fn_get_res(fd);
				if (res == NULL || res->count_connectors <= 0) {
					if (res != NULL)
						fn_free_res(res);
					close(fd);
					continue;
				}
				uint32_t found = 0;
				for (int c = 0; c < res->count_connectors && found < VENUS_KMS_MAX_OUTPUTS; c++) {
					struct kms_drm_connector *cn = fn_get_conn(fd, res->connectors[c]);
					if (cn == NULL)
						continue;
					if (cn->connection == 1 && cn->count_modes > 0) {
						if (found == 0)
							memset(&k->cfg.outputs, 0, sizeof(k->cfg.outputs));
						struct venus_kms_output_info *o = &k->cfg.outputs[found];
						o->output_id = found;
						o->connector_id = cn->connector_id;
						o->flags = VENUS_KMS_OUT_CONNECTED | VENUS_KMS_OUT_ACTIVE;
						o->dpms_state = VENUS_KMS_DPMS_ON;
						o->phys_width_mm = cn->mmWidth;
						o->phys_height_mm = cn->mmHeight;
						o->scale_percent = (cn->modes[0].hdisplay >= 2560 && cn->mmWidth > 0 && cn->mmWidth < 400) ? 200U : 100U;
						snprintf(o->name, sizeof(o->name), "%s-%u",
							kms_connector_type_name(cn->connector_type),
							cn->connector_type_id);
						uint32_t mc = (uint32_t)cn->count_modes;
						if (mc > VENUS_KMS_MAX_MODES)
							mc = VENUS_KMS_MAX_MODES;
						o->mode_count = mc;
						for (uint32_t m = 0; m < mc; m++) {
							o->modes[m].width = cn->modes[m].hdisplay;
							o->modes[m].height = cn->modes[m].vdisplay;
							o->modes[m].refresh_mhz = cn->modes[m].vrefresh * 1000U;
							o->modes[m].pixel_clock_khz = cn->modes[m].clock;
							o->modes[m].h_sync_start = cn->modes[m].hsync_start;
							o->modes[m].h_sync_end = cn->modes[m].hsync_end;
							o->modes[m].h_total = cn->modes[m].htotal;
							o->modes[m].v_sync_start = cn->modes[m].vsync_start;
							o->modes[m].v_sync_end = cn->modes[m].vsync_end;
							o->modes[m].v_total = cn->modes[m].vtotal;
							o->modes[m].flags = (cn->modes[m].type & 0x08U) ? 1U : 0U;
						}
						o->current_mode = o->modes[0];
						found++;
					}
					fn_free_conn(cn);
				}
				fn_free_res(res);
				if (found > 0) {
					k->drm_fd = fd;
					k->drm_lib = lib;
					k->drm_active = true;
					k->cfg.output_count = found;
					k->cfg.drm_active = 1;
					if (fn_get_ver != NULL && fn_free_ver != NULL) {
						struct kms_drm_version *ver = fn_get_ver(fd);
						if (ver != NULL) {
							if (ver->name != NULL && ver->name_len > 0)
								snprintf(k->cfg.driver_name, sizeof(k->cfg.driver_name),
									"%.*s", ver->name_len, ver->name);
							fn_free_ver(ver);
						}
					}
					break;
				}
				close(fd);
			}
		}
		if (!k->drm_active)
			dlclose(lib);
	}

	g->kms = k;
}

static void
kms_destroy_vk_resources(struct guestd_state *g, struct kms_state *k)
{
	struct vk_funcs *vk = &g->vk;
	if (!g->vk_ready || k == NULL)
		return;
	if (vk->DeviceWaitIdle != NULL)
		vk->DeviceWaitIdle(g->vk_device);
	if (k->stg_ptr != NULL && k->stg_mem != 0) {
		vk->UnmapMemory(g->vk_device, k->stg_mem);
		k->stg_ptr = NULL;
	}
	if (k->stg_buf != 0) {
		vk->DestroyBuffer(g->vk_device, k->stg_buf, NULL);
		k->stg_buf = 0;
	}
	if (k->stg_mem != 0) {
		vk->FreeMemory(g->vk_device, k->stg_mem, NULL);
		k->stg_mem = 0;
	}
	k->stg_cap = 0;
	if (k->scanout_img != 0) {
		vk->DestroyImage(g->vk_device, k->scanout_img, NULL);
		k->scanout_img = 0;
	}
	if (k->scanout_mem != 0) {
		vk->FreeMemory(g->vk_device, k->scanout_mem, NULL);
		k->scanout_mem = 0;
	}
	k->scanout_w = 0;
	k->scanout_h = 0;
	k->scanout_initialized = false;
}

static void
guestd_kms_destroy(struct guestd_state *g)
{
	struct kms_state *k = g->kms;
	if (k == NULL)
		return;
	kms_destroy_vk_resources(g, k);
	if (k->drm_fd >= 0)
		close(k->drm_fd);
	if (k->drm_lib != NULL)
		dlclose(k->drm_lib);
	memset(k, 0, sizeof(*k));
	free(k);
	g->kms = NULL;
}

static bool
kms_ensure_vk_targets(struct guestd_state *g, struct kms_state *k,
	uint32_t w, uint32_t h)
{
	struct vk_funcs *vk = &g->vk;
	if (!g->vk_ready || vk->CmdCopyBufferToImage == NULL)
		return false;

	VkDeviceSize bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4ULL;

	if (k->scanout_img == 0 || k->scanout_w != w || k->scanout_h != h) {
		kms_destroy_vk_resources(g, k);

		struct VkImageCreateInfo ici;
		memset(&ici, 0, sizeof(ici));
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = VK_FORMAT_B8G8R8A8_UNORM;
		ici.extent.width = w;
		ici.extent.height = h;
		ici.extent.depth = 1;
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		if (vk->CreateImage(g->vk_device, &ici, NULL, &k->scanout_img) != VK_SUCCESS)
			return false;

		struct VkMemoryRequirements mr;
		vk->GetImageMemoryRequirements(g->vk_device, k->scanout_img, &mr);
		uint32_t mt = vk_find_memory_type(&g->vk_mem_props, mr.memoryTypeBits,
			VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (mt == UINT32_MAX)
			mt = vk_find_memory_type(&g->vk_mem_props, mr.memoryTypeBits, 0);
		if (mt == UINT32_MAX) {
			kms_destroy_vk_resources(g, k);
			return false;
		}
		struct VkMemoryAllocateInfo mai;
		memset(&mai, 0, sizeof(mai));
		mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		mai.allocationSize = mr.size;
		mai.memoryTypeIndex = mt;
		if (vk->AllocateMemory(g->vk_device, &mai, NULL, &k->scanout_mem) != VK_SUCCESS ||
		    vk->BindImageMemory(g->vk_device, k->scanout_img, k->scanout_mem, 0) != VK_SUCCESS) {
			kms_destroy_vk_resources(g, k);
			return false;
		}
		k->scanout_w = w;
		k->scanout_h = h;
		k->scanout_initialized = false;
	}

	if (k->stg_buf == 0 || k->stg_cap < bytes) {
		if (k->stg_ptr != NULL && k->stg_mem != 0) {
			vk->UnmapMemory(g->vk_device, k->stg_mem);
			k->stg_ptr = NULL;
		}
		if (k->stg_buf != 0) {
			vk->DestroyBuffer(g->vk_device, k->stg_buf, NULL);
			k->stg_buf = 0;
		}
		if (k->stg_mem != 0) {
			vk->FreeMemory(g->vk_device, k->stg_mem, NULL);
			k->stg_mem = 0;
		}
		k->stg_cap = 0;

		struct VkBufferCreateInfo bci;
		memset(&bci, 0, sizeof(bci));
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = bytes;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		if (vk->CreateBuffer(g->vk_device, &bci, NULL, &k->stg_buf) != VK_SUCCESS)
			return false;

		struct VkMemoryRequirements mr;
		vk->GetBufferMemoryRequirements(g->vk_device, k->stg_buf, &mr);
		uint32_t mt = vk_find_memory_type(&g->vk_mem_props, mr.memoryTypeBits,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
			| VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
		if (mt == UINT32_MAX) {
			mt = vk_find_memory_type(&g->vk_mem_props, mr.memoryTypeBits,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		}
		if (mt == UINT32_MAX) {
			kms_destroy_vk_resources(g, k);
			return false;
		}
		struct VkMemoryAllocateInfo mai;
		memset(&mai, 0, sizeof(mai));
		mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		mai.allocationSize = mr.size;
		mai.memoryTypeIndex = mt;
		if (vk->AllocateMemory(g->vk_device, &mai, NULL, &k->stg_mem) != VK_SUCCESS ||
		    vk->BindBufferMemory(g->vk_device, k->stg_buf, k->stg_mem, 0) != VK_SUCCESS ||
		    vk->MapMemory(g->vk_device, k->stg_mem, 0, bytes, 0, &k->stg_ptr) != VK_SUCCESS) {
			kms_destroy_vk_resources(g, k);
			return false;
		}
		k->stg_cap = bytes;
	}
	return true;
}

static void
guestd_handle_kms_get_config(struct guestd_state *g, const struct venus_msg_header *req)
{
	if (g->kms == NULL)
		guestd_kms_init(g);
	if (g->kms == NULL) {
		send_generic_reply(g, req, VENUS_ERR_NOMEM);
		return;
	}
	g->kms->cfg.vram_composite_active = g->vk_ready ? 1U : 0U;

	struct venus_msg_header rsp_hdr;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	rsp_hdr.opcode = VENUS_RSP_KMS_GET_CONFIG;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;
	rsp_hdr.status = VENUS_OK;
	guestd_push_g2h(g, &rsp_hdr, &g->kms->cfg, sizeof(g->kms->cfg));
}

static void
guestd_handle_kms_set_mode(struct guestd_state *g, const struct venus_msg_header *req,
	const uint8_t *payload)
{
	if (g->kms == NULL)
		guestd_kms_init(g);
	if (g->kms == NULL || req->payload_size < sizeof(struct venus_cmd_kms_set_mode)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct venus_cmd_kms_set_mode cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	if (cmd.output_id >= g->kms->cfg.output_count) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct venus_kms_output_info *o = &g->kms->cfg.outputs[cmd.output_id];
	if (cmd.width > 0 && cmd.height > 0) {
		if (cmd.width < 64 || cmd.width > 8192 || cmd.height < 64 || cmd.height > 8192) {
			send_generic_reply(g, req, VENUS_ERR_INVALID);
			return;
		}
		bool matched = false;
		for (uint32_t i = 0; i < o->mode_count && i < VENUS_KMS_MAX_MODES; i++) {
			if (o->modes[i].width == cmd.width && o->modes[i].height == cmd.height &&
			    (cmd.refresh_mhz == 0 || o->modes[i].refresh_mhz == cmd.refresh_mhz)) {
				o->current_mode = o->modes[i];
				matched = true;
				break;
			}
		}
		if (!matched) {
			o->current_mode.width = cmd.width;
			o->current_mode.height = cmd.height;
			o->current_mode.refresh_mhz = cmd.refresh_mhz ? cmd.refresh_mhz : 60000U;
		}
	}
	if (cmd.dpms_state != 0)
		o->dpms_state = cmd.dpms_state;
	if (cmd.vrr_enable == 1U && (o->flags & VENUS_KMS_OUT_VRR_CAPABLE) != 0)
		o->flags |= VENUS_KMS_OUT_VRR_ENABLED;
	else if (cmd.vrr_enable == 0U)
		o->flags &= ~VENUS_KMS_OUT_VRR_ENABLED;

	send_generic_reply(g, req, VENUS_OK);
}

static void
guestd_handle_kms_set_cursor(struct guestd_state *g, const struct venus_msg_header *req,
	const uint8_t *payload)
{
	if (g->kms == NULL)
		guestd_kms_init(g);
	if (g->kms == NULL || req->payload_size < sizeof(struct venus_cmd_kms_set_cursor)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct venus_cmd_kms_set_cursor cmd;
	memcpy(&cmd, payload, sizeof(cmd));
	if (cmd.output_id >= g->kms->cfg.output_count) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct kms_state *k = g->kms;
	k->cursor_visible = (cmd.visible != 0);
	k->cursor_x = cmd.x;
	k->cursor_y = cmd.y;
	k->cursor_hot_x = cmd.hot_x;
	k->cursor_hot_y = cmd.hot_y;
	if (cmd.cursor_resource_id != 0 && cmd.width > 0 && cmd.height > 0 &&
	    cmd.width <= VENUS_KMS_MAX_CURSOR_DIM && cmd.height <= VENUS_KMS_MAX_CURSOR_DIM) {
		uint64_t cbytes = (uint64_t)cmd.width * (uint64_t)cmd.height * 4ULL;
		if (!guestd_shm_range_valid(g, cmd.cursor_shm_offset, cbytes)) {
			send_generic_reply(g, req, VENUS_ERR_INVALID);
			return;
		}
		memcpy(k->cursor_pixels, g->shm_base + cmd.cursor_shm_offset, (size_t)cbytes);
		k->cursor_w = cmd.width;
		k->cursor_h = cmd.height;
	}
	send_generic_reply(g, req, VENUS_OK);
}

static void
guestd_handle_kms_present_frame(struct guestd_state *g, const struct venus_msg_header *req,
	const uint8_t *payload)
{
	if (g->kms == NULL)
		guestd_kms_init(g);
	if (g->kms == NULL || req->payload_size < sizeof(struct venus_cmd_kms_present_frame)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct kms_state *k = g->kms;
	if (k->suspended) {
		send_generic_reply(g, req, VENUS_ERR_AGAIN);
		return;
	}

	struct venus_cmd_kms_present_frame cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	uint64_t row_bytes = (uint64_t)cmd.desktop_width * 4ULL;
	uint64_t total_shm = (uint64_t)cmd.desktop_stride * (uint64_t)cmd.desktop_height;
	if (cmd.output_id >= k->cfg.output_count ||
	    cmd.desktop_width == 0 || cmd.desktop_height == 0 ||
	    cmd.desktop_width > 8192U || cmd.desktop_height > 8192U ||
	    (uint64_t)cmd.desktop_stride < row_bytes ||
	    cmd.overlay_count > VENUS_KMS_MAX_OVERLAYS ||
	    !guestd_shm_range_valid(g, cmd.desktop_shm_offset, total_shm)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	uint32_t dx = cmd.dirty_x;
	uint32_t dy = cmd.dirty_y;
	uint32_t dw = cmd.dirty_w ? cmd.dirty_w : cmd.desktop_width;
	uint32_t dh = cmd.dirty_h ? cmd.dirty_h : cmd.desktop_height;
	if (dx >= cmd.desktop_width || dy >= cmd.desktop_height) {
		dx = 0; dy = 0; dw = cmd.desktop_width; dh = cmd.desktop_height;
	}
	if (dw > cmd.desktop_width - dx)
		dw = cmd.desktop_width - dx;
	if (dh > cmd.desktop_height - dy)
		dh = cmd.desktop_height - dy;

	uint64_t t0 = monotonic_ns();
	uint32_t overlays_done = 0;
	uint32_t used_gpu = 0;
	uint32_t crc = 0;

	if (kms_ensure_vk_targets(g, k, cmd.desktop_width, cmd.desktop_height)) {
		struct vk_funcs *vk = &g->vk;
		/* If scanout image was just allocated, upload the full 2D desktop once */
		if (!k->scanout_initialized) {
			dx = 0; dy = 0;
			dw = cmd.desktop_width;
			dh = cmd.desktop_height;
		}
		const uint8_t *shm_src = g->shm_base + cmd.desktop_shm_offset;
		uint8_t *stg_dst = (uint8_t *)k->stg_ptr;
		for (uint32_t y = 0; y < dh; y++) {
			memcpy(stg_dst + (size_t)y * dw * 4U,
				shm_src + (size_t)(dy + y) * cmd.desktop_stride + (size_t)dx * 4U,
				(size_t)dw * 4U);
		}

		VkCommandBuffer cb = NULL;
		VkFence fence = NULL;
		struct VkCommandBufferAllocateInfo cbai;
		memset(&cbai, 0, sizeof(cbai));
		cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		cbai.commandPool = g->vk_cmd_pool;
		cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbai.commandBufferCount = 1;
		VkResult vr = vk->AllocateCommandBuffers(g->vk_device, &cbai, &cb);
		if (vr == VK_SUCCESS) {
			struct VkCommandBufferBeginInfo cbbi;
			memset(&cbbi, 0, sizeof(cbbi));
			cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			vr = vk->BeginCommandBuffer(cb, &cbbi);
		}
		if (vr == VK_SUCCESS) {
			/* Transition scanout VRAM image -> TRANSFER_DST_OPTIMAL */
			struct VkImageMemoryBarrier imb;
			memset(&imb, 0, sizeof(imb));
			imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			imb.srcAccessMask = 0;
			imb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			imb.oldLayout = k->scanout_initialized
				? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
				: VK_IMAGE_LAYOUT_UNDEFINED;
			imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imb.image = k->scanout_img;
			imb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			imb.subresourceRange.levelCount = 1;
			imb.subresourceRange.layerCount = 1;
			vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);

			/* 1. Upload dirty rect of 2D desktop SHM -> VRAM scanout image */
			struct VkBufferImageCopy reg;
			memset(&reg, 0, sizeof(reg));
			reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			reg.imageSubresource.layerCount = 1;
			reg.imageOffset.x = (int32_t)dx;
			reg.imageOffset.y = (int32_t)dy;
			reg.imageExtent.width = dw;
			reg.imageExtent.height = dh;
			reg.imageExtent.depth = 1;
			vk->CmdCopyBufferToImage(cb, k->stg_buf, k->scanout_img,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

			/* 2. Composite VRAM-resident 3D swapchain overlays directly in GPU VRAM! */
			if (g->rvk != NULL && vk->CmdBlitImage != NULL) {
				for (uint32_t i = 0; i < cmd.overlay_count; i++) {
					const struct venus_kms_overlay_rect *ov = &cmd.overlays[i];
					if ((ov->flags & VENUS_KMS_OVERLAY_SRC_VRAM_VK) == 0 ||
					    ov->dst_w == 0 || ov->dst_h == 0)
						continue;
					struct rvk_img_entry *im = rvk_find_img(g->rvk, ov->vk_image_id);
					if (im == NULL || im->width == 0 || im->height == 0)
						continue;

					int32_t sx1 = (int32_t)(ov->src_w ? ov->src_w : im->width);
					int32_t sy1 = (int32_t)(ov->src_h ? ov->src_h : im->height);
					if ((uint32_t)sx1 > im->width)
						sx1 = (int32_t)im->width;
					if ((uint32_t)sy1 > im->height)
						sy1 = (int32_t)im->height;

					int32_t dx0 = ov->dst_x < 0 ? 0 : ov->dst_x;
					int32_t dy0 = ov->dst_y < 0 ? 0 : ov->dst_y;
					int32_t dx1 = ov->dst_x + (int32_t)ov->dst_w;
					int32_t dy1 = ov->dst_y + (int32_t)ov->dst_h;
					if (dx1 > (int32_t)cmd.desktop_width)
						dx1 = (int32_t)cmd.desktop_width;
					if (dy1 > (int32_t)cmd.desktop_height)
						dy1 = (int32_t)cmd.desktop_height;
					if (dx0 >= dx1 || dy0 >= dy1)
						continue;

					struct VkImageBlit blit;
					memset(&blit, 0, sizeof(blit));
					blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					blit.srcSubresource.layerCount = 1;
					blit.srcOffsets[1].x = sx1;
					blit.srcOffsets[1].y = sy1;
					blit.srcOffsets[1].z = 1;
					blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					blit.dstSubresource.layerCount = 1;
					blit.dstOffsets[0].x = dx0;
					blit.dstOffsets[0].y = dy0;
					blit.dstOffsets[1].x = dx1;
					blit.dstOffsets[1].y = dy1;
					blit.dstOffsets[1].z = 1;

					vk->CmdBlitImage(cb, im->handle,
						VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
						k->scanout_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						1, &blit, 1 /* VK_FILTER_LINEAR */);
					overlays_done++;
				}
			}

			/* Transition scanout VRAM image -> TRANSFER_SRC_OPTIMAL */
			memset(&imb, 0, sizeof(imb));
			imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			imb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			imb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			imb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imb.image = k->scanout_img;
			imb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			imb.subresourceRange.levelCount = 1;
			imb.subresourceRange.layerCount = 1;
			vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);

			/* Optional verification readback (never performed in normal Mode-B scanout) */
			if ((cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) != 0) {
				struct VkBufferImageCopy rb;
				memset(&rb, 0, sizeof(rb));
				rb.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				rb.imageSubresource.layerCount = 1;
				rb.imageExtent.width = cmd.desktop_width;
				rb.imageExtent.height = cmd.desktop_height;
				rb.imageExtent.depth = 1;
				vk->CmdCopyImageToBuffer(cb, k->scanout_img,
					VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
					k->stg_buf, 1, &rb);
			}
			vr = vk->EndCommandBuffer(cb);
		}
		if (vr == VK_SUCCESS) {
			struct VkFenceCreateInfo fci;
			memset(&fci, 0, sizeof(fci));
			fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
			vr = vk->CreateFence(g->vk_device, &fci, NULL, &fence);
		}
		if (vr == VK_SUCCESS) {
			struct VkSubmitInfo si;
			memset(&si, 0, sizeof(si));
			si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
			si.commandBufferCount = 1;
			si.pCommandBuffers = &cb;
			vr = vk->QueueSubmit(g->vk_queue, 1, &si, fence);
		}
		if (vr == VK_SUCCESS)
			vr = vk->WaitForFences(g->vk_device, 1, &fence, 1, 10000000000ULL);
		if (fence != NULL)
			vk->DestroyFence(g->vk_device, fence, NULL);
		if (cb != NULL)
			vk->FreeCommandBuffers(g->vk_device, g->vk_cmd_pool, 1, &cb);

		if (vr == VK_SUCCESS) {
			k->scanout_initialized = true;
			used_gpu = 1U;
			if ((cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) != 0) {
				VkDeviceSize fb_bytes = (VkDeviceSize)cmd.desktop_width
					* (VkDeviceSize)cmd.desktop_height * 4ULL;
				crc = venus_crc32(k->stg_ptr, (size_t)fb_bytes);
				if (cmd.readback_shm_offset != 0 &&
				    guestd_shm_range_valid(g, cmd.readback_shm_offset, fb_bytes)) {
					memcpy(g->shm_base + cmd.readback_shm_offset,
						k->stg_ptr, (size_t)fb_bytes);
				}
			}
		}
	}

	uint64_t t1 = monotonic_ns();
	struct venus_msg_header rsp_hdr;
	struct venus_rsp_kms_present_frame rsp;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	memset(&rsp, 0, sizeof(rsp));
	rsp_hdr.opcode = VENUS_RSP_KMS_PRESENT_FRAME;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;
	rsp_hdr.status = VENUS_OK;

	rsp.frame_seq = cmd.frame_seq;
	rsp.composite_time_ns = (t1 >= t0) ? (t1 - t0) : 0;
	rsp.vblank_time_ns = t1;
	rsp.composited_crc32 = crc;
	rsp.overlays_composited = overlays_done;
	rsp.used_vram_gpu = used_gpu;
	rsp.drm_flipped = k->drm_active ? 1U : 0U;

	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}

static void
guestd_handle_power_state(struct guestd_state *g, const struct venus_msg_header *req,
	const uint8_t *payload)
{
	if (g->kms == NULL)
		guestd_kms_init(g);
	if (g->kms == NULL || req->payload_size < sizeof(struct venus_cmd_power_state)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct venus_cmd_power_state cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	uint64_t t0 = monotonic_ns();
	if (cmd.command == VENUS_POWER_CMD_SUSPEND) {
		if (g->vk_ready && g->vk.DeviceWaitIdle != NULL)
			g->vk.DeviceWaitIdle(g->vk_device);
		g->kms->suspended = true;
	} else if (cmd.command == VENUS_POWER_CMD_RESUME) {
		g->kms->suspended = false;
		g->kms->scanout_initialized = false;
	} else if (cmd.command != VENUS_POWER_CMD_QUERY) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	uint32_t active_ctxs = 0;
	for (size_t i = 0; i < GUESTD_MAX_CONTEXTS; i++) {
		if (g->contexts[i].in_use)
			active_ctxs++;
	}
	uint64_t t1 = monotonic_ns();

	struct venus_msg_header rsp_hdr;
	struct venus_rsp_power_state rsp;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	memset(&rsp, 0, sizeof(rsp));
	rsp_hdr.opcode = VENUS_RSP_POWER_STATE;
	rsp_hdr.request_id = req->request_id;
	rsp_hdr.ctx_id = req->ctx_id;
	rsp_hdr.status = VENUS_OK;
	rsp.suspended = g->kms->suspended ? 1U : 0U;
	rsp.active_contexts = active_ctxs;
	rsp.transition_ns = (t1 >= t0) ? (t1 - t0) : 0;
	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}

#endif /* _VENUS_GUESTD_KMS_H_ */
