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
#include <dirent.h>
#include <sys/ioctl.h>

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

struct kms_drm_encoder {
	uint32_t encoder_id;
	uint32_t encoder_type;
	uint32_t crtc_id;
	uint32_t possible_crtcs;
	uint32_t possible_clones;
};

struct kms_drm_clip_rect {
	uint16_t x1, y1, x2, y2;
};

/* Linux DRM dumb-buffer ioctls (ABI-stable since Linux 3.0) */
struct kms_drm_create_dumb {
	uint32_t height;
	uint32_t width;
	uint32_t bpp;
	uint32_t flags;
	uint32_t handle;
	uint32_t pitch;
	uint64_t size;
};

struct kms_drm_map_dumb {
	uint32_t handle;
	uint32_t pad;
	uint64_t offset;
};

struct kms_drm_destroy_dumb {
	uint32_t handle;
};

struct kms_drm_gem_close {
	uint32_t handle;
	uint32_t pad;
};

struct kms_drm_plane_res {
	uint32_t count_planes;
	uint32_t *planes;
};

struct kms_drm_plane {
	uint32_t count_formats;
	uint32_t *formats;
	uint32_t plane_id;
	uint32_t crtc_id;
	uint32_t fb_id;
	uint32_t crtc_x, crtc_y;
	uint32_t x, y;
	uint32_t possible_crtcs;
	uint32_t gamma_size;
};

struct kms_drm_obj_props {
	uint32_t count_props;
	uint32_t *props;
	uint64_t *prop_values;
};

struct kms_drm_prop {
	uint32_t prop_id;
	uint32_t flags;
	char name[32];
	int count_values;
	uint64_t *values;
	int count_enums;
	void *enums;
	int count_blobs;
	uint32_t *blob_ids;
};

struct kms_drm_event {
	uint32_t type;
	uint32_t length;
};

struct kms_drm_event_vblank {
	struct kms_drm_event base;
	uint64_t user_data;
	uint32_t tv_sec;
	uint32_t tv_usec;
	uint32_t sequence;
	uint32_t crtc_id;
};

#define KMS_DRM_IOCTL_GEM_CLOSE		_IOW('d', 0x09, struct kms_drm_gem_close)
#define KMS_DRM_IOCTL_MODE_CREATE_DUMB	_IOWR('d', 0xB2, struct kms_drm_create_dumb)
#define KMS_DRM_IOCTL_MODE_MAP_DUMB	_IOWR('d', 0xB3, struct kms_drm_map_dumb)
#define KMS_DRM_IOCTL_MODE_DESTROY_DUMB	_IOWR('d', 0xB4, struct kms_drm_destroy_dumb)

#define KMS_DRM_CLIENT_CAP_UNIVERSAL_PLANES	2ULL
#define KMS_DRM_CLIENT_CAP_ATOMIC		3ULL
#define KMS_DRM_MODE_OBJECT_CRTC		0xCCCCCCCCU
#define KMS_DRM_MODE_OBJECT_CONNECTOR		0xC0C0C0C0U
#define KMS_DRM_MODE_OBJECT_PLANE		0xEEEEEEEEU
#define KMS_DRM_MODE_PAGE_FLIP_EVENT		0x01U
#define KMS_DRM_MODE_ATOMIC_NONBLOCK		0x0200U
#define KMS_DRM_MODE_ATOMIC_ALLOW_MODESET	0x0400U
#define KMS_DRM_EVENT_FLIP_COMPLETE		0x02U
#define KMS_DRM_FORMAT_XRGB8888			0x34325258U
#define KMS_DMABUF_SLOTS			2U

struct kms_dmabuf_slot {
	VkImage img;
	VkDeviceMemory mem;
	uint32_t gem_handle;
	uint32_t fb_id;
	uint32_t pitch;
	uint32_t offset;
	bool initialized;
	bool border_dirty;
	bool dirty_full;
	bool dirty_valid;
	uint32_t dirty_x;
	uint32_t dirty_y;
	uint32_t dirty_w;
	uint32_t dirty_h;
};

static inline void
kms_slot_mark_full(struct kms_dmabuf_slot *s)
{
	if (s == NULL)
		return;
	s->dirty_full = true;
	s->dirty_valid = false;
}

static inline void
kms_slot_mark_dirty(struct kms_dmabuf_slot *s, uint32_t x, uint32_t y,
	uint32_t w, uint32_t h)
{
	if (s == NULL || w == 0 || h == 0 || s->dirty_full)
		return;
	uint64_t x1_new = (uint64_t)x + (uint64_t)w;
	uint64_t y1_new = (uint64_t)y + (uint64_t)h;
	if (x1_new > UINT32_MAX)
		x1_new = UINT32_MAX;
	if (y1_new > UINT32_MAX)
		y1_new = UINT32_MAX;
	if (x1_new <= x || y1_new <= y)
		return;
	if (!s->dirty_valid) {
		s->dirty_x = x;
		s->dirty_y = y;
		s->dirty_w = (uint32_t)(x1_new - x);
		s->dirty_h = (uint32_t)(y1_new - y);
		s->dirty_valid = true;
		return;
	}
	uint32_t x0 = (x < s->dirty_x) ? x : s->dirty_x;
	uint32_t y0 = (y < s->dirty_y) ? y : s->dirty_y;
	uint64_t x1_old = (uint64_t)s->dirty_x + (uint64_t)s->dirty_w;
	uint64_t y1_old = (uint64_t)s->dirty_y + (uint64_t)s->dirty_h;
	uint64_t x1 = (x1_new > x1_old) ? x1_new : x1_old;
	uint64_t y1 = (y1_new > y1_old) ? y1_new : y1_old;
	if (x1 > UINT32_MAX)
		x1 = UINT32_MAX;
	if (y1 > UINT32_MAX)
		y1 = UINT32_MAX;
	s->dirty_x = x0;
	s->dirty_y = y0;
	s->dirty_w = (uint32_t)(x1 - x0);
	s->dirty_h = (uint32_t)(y1 - y0);
}

struct kms_state {
	bool initialized;
	bool suspended;
	bool drm_active;
	int drm_fd;
	void *drm_lib;

	/* Live DRM/KMS scanout & hardware cursor state (output 0) */
	uint32_t drm_connector_id;
	uint32_t drm_crtc_id;
	uint32_t drm_crtc_index;
	uint32_t drm_primary_plane_id;
	uint32_t drm_mode_count;
	struct kms_drm_mode_info drm_modes[VENUS_KMS_MAX_MODES];
	struct kms_drm_mode_info drm_cur_mode;
	int (*fn_set_client_cap)(int, uint64_t, uint64_t);
	int (*fn_add_fb)(int, uint32_t, uint32_t, uint8_t, uint8_t, uint32_t,
		uint32_t, uint32_t *);
	int (*fn_add_fb2)(int, uint32_t, uint32_t, uint32_t, const uint32_t[4],
		const uint32_t[4], const uint32_t[4], uint32_t *, uint32_t);
	int (*fn_rm_fb)(int, uint32_t);
	int (*fn_prime_fd_to_handle)(int, int, uint32_t *);
	int (*fn_set_crtc)(int, uint32_t, uint32_t, uint32_t, uint32_t,
		uint32_t *, int, struct kms_drm_mode_info *);
	int (*fn_page_flip)(int, uint32_t, uint32_t, uint32_t, void *);
	int (*fn_dirty_fb)(int, uint32_t, struct kms_drm_clip_rect *, uint32_t);
	int (*fn_set_cursor)(int, uint32_t, uint32_t, uint32_t, uint32_t);
	int (*fn_move_cursor)(int, uint32_t, int, int);
	struct kms_drm_plane_res *(*fn_get_plane_res)(int);
	void (*fn_free_plane_res)(struct kms_drm_plane_res *);
	struct kms_drm_plane *(*fn_get_plane)(int, uint32_t);
	void (*fn_free_plane)(struct kms_drm_plane *);
	struct kms_drm_obj_props *(*fn_obj_get_props)(int, uint32_t, uint32_t);
	void (*fn_free_obj_props)(struct kms_drm_obj_props *);
	struct kms_drm_prop *(*fn_get_prop)(int, uint32_t);
	void (*fn_free_prop)(struct kms_drm_prop *);
	int (*fn_create_prop_blob)(int, const void *, size_t, uint32_t *);
	int (*fn_destroy_prop_blob)(int, uint32_t);
	void *(*fn_atomic_alloc)(void);
	void (*fn_atomic_free)(void *);
	int (*fn_atomic_add_prop)(void *, uint32_t, uint32_t, uint64_t);
	int (*fn_atomic_commit)(int, void *, uint32_t, void *);

	/* DRM Atomic property IDs (0 if unavailable) */
	bool drm_atomic_ready;
	uint32_t prop_conn_crtc_id;
	uint32_t prop_crtc_active;
	uint32_t prop_crtc_mode_id;
	uint32_t prop_crtc_vrr_enabled;
	uint32_t prop_plane_fb_id;
	uint32_t prop_plane_crtc_id;
	uint32_t prop_plane_src_x;
	uint32_t prop_plane_src_y;
	uint32_t prop_plane_src_w;
	uint32_t prop_plane_src_h;
	uint32_t prop_plane_crtc_x;
	uint32_t prop_plane_crtc_y;
	uint32_t prop_plane_crtc_w;
	uint32_t prop_plane_crtc_h;
	uint32_t drm_mode_blob_id;
	bool drm_atomic_modeset_done;
	bool drm_flip_pending;
	uint64_t drm_flip_submit_ns;
	uint64_t last_vblank_ns;
	uint64_t vblank_seq;

	/* Zero-readback double-buffered VRAM DMA-BUF scanout pool */
	bool dmabuf_active;
	bool dmabuf_failed;
	uint32_t dmabuf_w;
	uint32_t dmabuf_h;
	uint32_t dmabuf_next;
	struct kms_dmabuf_slot dmabuf_slots[KMS_DMABUF_SLOTS];
	uint32_t last_overlay_count;
	int32_t last_ov_x[VENUS_KMS_MAX_OVERLAYS];
	int32_t last_ov_y[VENUS_KMS_MAX_OVERLAYS];
	uint32_t last_ov_w[VENUS_KMS_MAX_OVERLAYS];
	uint32_t last_ov_h[VENUS_KMS_MAX_OVERLAYS];

	uint32_t drm_fb_handle;
	uint32_t drm_fb_id;
	uint32_t drm_fb_pitch;
	uint64_t drm_fb_size;
	uint8_t *drm_fb_ptr;
	uint32_t drm_fb_w;
	uint32_t drm_fb_h;
	bool drm_crtc_set;

	uint32_t drm_cur_handle;
	uint32_t drm_cur_pitch;
	uint64_t drm_cur_size;
	uint8_t *drm_cur_ptr;

	char backlight_path[300];
	uint32_t backlight_max;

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
	bool vk_scanout_dirty;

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
		struct kms_drm_encoder *(*fn_get_enc)(int, uint32_t) = NULL;
		void (*fn_free_enc)(struct kms_drm_encoder *) = NULL;

		*(void **)&fn_get_ver = dlsym(lib, "drmGetVersion");
		*(void **)&fn_free_ver = dlsym(lib, "drmFreeVersion");
		*(void **)&fn_get_res = dlsym(lib, "drmModeGetResources");
		*(void **)&fn_free_res = dlsym(lib, "drmModeFreeResources");
		*(void **)&fn_get_conn = dlsym(lib, "drmModeGetConnector");
		*(void **)&fn_free_conn = dlsym(lib, "drmModeFreeConnector");
		*(void **)&fn_get_enc = dlsym(lib, "drmModeGetEncoder");
		*(void **)&fn_free_enc = dlsym(lib, "drmModeFreeEncoder");
		*(void **)&k->fn_set_client_cap = dlsym(lib, "drmSetClientCap");
		*(void **)&k->fn_add_fb = dlsym(lib, "drmModeAddFB");
		*(void **)&k->fn_add_fb2 = dlsym(lib, "drmModeAddFB2");
		*(void **)&k->fn_rm_fb = dlsym(lib, "drmModeRmFB");
		*(void **)&k->fn_prime_fd_to_handle = dlsym(lib, "drmPrimeFDToHandle");
		*(void **)&k->fn_set_crtc = dlsym(lib, "drmModeSetCrtc");
		*(void **)&k->fn_page_flip = dlsym(lib, "drmModePageFlip");
		*(void **)&k->fn_dirty_fb = dlsym(lib, "drmModeDirtyFB");
		*(void **)&k->fn_set_cursor = dlsym(lib, "drmModeSetCursor");
		*(void **)&k->fn_move_cursor = dlsym(lib, "drmModeMoveCursor");
		*(void **)&k->fn_get_plane_res = dlsym(lib, "drmModeGetPlaneResources");
		*(void **)&k->fn_free_plane_res = dlsym(lib, "drmModeFreePlaneResources");
		*(void **)&k->fn_get_plane = dlsym(lib, "drmModeGetPlane");
		*(void **)&k->fn_free_plane = dlsym(lib, "drmModeFreePlane");
		*(void **)&k->fn_obj_get_props = dlsym(lib, "drmModeObjectGetProperties");
		*(void **)&k->fn_free_obj_props = dlsym(lib, "drmModeFreeObjectProperties");
		*(void **)&k->fn_get_prop = dlsym(lib, "drmModeGetProperty");
		*(void **)&k->fn_free_prop = dlsym(lib, "drmModeFreeProperty");
		*(void **)&k->fn_create_prop_blob = dlsym(lib, "drmModeCreatePropertyBlob");
		*(void **)&k->fn_destroy_prop_blob = dlsym(lib, "drmModeDestroyPropertyBlob");
		*(void **)&k->fn_atomic_alloc = dlsym(lib, "drmModeAtomicAlloc");
		*(void **)&k->fn_atomic_free = dlsym(lib, "drmModeAtomicFree");
		*(void **)&k->fn_atomic_add_prop = dlsym(lib, "drmModeAtomicAddProperty");
		*(void **)&k->fn_atomic_commit = dlsym(lib, "drmModeAtomicCommit");

		if (fn_get_res != NULL && fn_free_res != NULL &&
		    fn_get_conn != NULL && fn_free_conn != NULL) {
			for (int card = 0; card < 4; card++) {
				char devpath[32];
				snprintf(devpath, sizeof(devpath), "/dev/dri/card%d", card);
				int fd = open(devpath, O_RDWR | O_CLOEXEC | O_NONBLOCK);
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
						if (found == 0) {
							k->drm_connector_id = cn->connector_id;
							k->drm_mode_count = mc;
							memcpy(k->drm_modes, cn->modes,
								mc * sizeof(struct kms_drm_mode_info));
							k->drm_cur_mode = k->drm_modes[0];
							if (cn->encoder_id != 0 && fn_get_enc != NULL &&
							    fn_free_enc != NULL) {
								struct kms_drm_encoder *enc = fn_get_enc(fd, cn->encoder_id);
								if (enc != NULL) {
									if (enc->crtc_id != 0)
										k->drm_crtc_id = enc->crtc_id;
									else if (enc->possible_crtcs != 0 && res->count_crtcs > 0) {
										for (int ci = 0; ci < res->count_crtcs && ci < 32; ci++) {
											if ((enc->possible_crtcs & (1U << ci)) != 0) {
												k->drm_crtc_id = res->crtcs[ci];
												break;
											}
										}
									}
									fn_free_enc(enc);
								}
							}
							if (k->drm_crtc_id == 0 && res->count_crtcs > 0)
								k->drm_crtc_id = res->crtcs[0];
						}
						/*
						 * Fixed-mode laptop panels (eDP/LVDS) typically advertise only
						 * a single native EDID mode (e.g. 2880x1800 on Retina). Append
						 * standard scaled resolutions <= native so Haiku's Screen
						 * preferences can switch resolutions cleanly while keeping
						 * the physical CRTC locked to the native panel timing.
						 */
						if (o->mode_count > 0 && o->mode_count < VENUS_KMS_MAX_MODES) {
							uint32_t nat_w = o->modes[0].width;
							uint32_t nat_h = o->modes[0].height;
							uint32_t nat_ref = o->modes[0].refresh_mhz
								? o->modes[0].refresh_mhz : 60000U;
							static const uint32_t scaled_presets[][2] = {
								{ 2560, 1600 }, { 2560, 1440 }, { 2048, 1280 },
								{ 1920, 1200 }, { 1920, 1080 }, { 1680, 1050 },
								{ 1600, 900 },  { 1440, 900 },  { 1366, 768 },
								{ 1280, 1024 }, { 1280, 800 },  { 1280, 720 },
								{ 1024, 768 },  { 800, 600 }
							};
							/* Include exact 2x HiDPI half-native first when applicable */
							uint32_t half_w = ((nat_w & 1U) == 0) ? (nat_w / 2U) : 0U;
							uint32_t half_h = ((nat_h & 1U) == 0) ? (nat_h / 2U) : 0U;
							size_t preset_count = sizeof(scaled_presets) / sizeof(scaled_presets[0]);
							for (size_t pi = 0; pi <= preset_count && o->mode_count < VENUS_KMS_MAX_MODES; pi++) {
								uint32_t cw = (pi == 0) ? half_w : scaled_presets[pi - 1][0];
								uint32_t ch = (pi == 0) ? half_h : scaled_presets[pi - 1][1];
								if (cw < 800U || ch < 600U || cw > nat_w || ch > nat_h)
									continue;
								bool dup = false;
								for (uint32_t ei = 0; ei < o->mode_count; ei++) {
									if (o->modes[ei].width == cw && o->modes[ei].height == ch) {
										dup = true;
										break;
									}
								}
								if (dup)
									continue;
								struct venus_kms_mode *nm = &o->modes[o->mode_count++];
								memset(nm, 0, sizeof(*nm));
								nm->width = cw;
								nm->height = ch;
								nm->refresh_mhz = nat_ref;
								nm->h_sync_start = (uint16_t)(cw + 48U);
								nm->h_sync_end = (uint16_t)(cw + 80U);
								nm->h_total = (uint16_t)(cw + 160U);
								nm->v_sync_start = (uint16_t)(ch + 3U);
								nm->v_sync_end = (uint16_t)(ch + 8U);
								nm->v_total = (uint16_t)(ch + 30U);
								nm->pixel_clock_khz = (uint32_t)(
									((uint64_t)nm->h_total * (uint64_t)nm->v_total
									* (uint64_t)nat_ref + 500000ULL) / 1000000ULL);
								nm->flags = 0;
							}
						}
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
					/* Locate crtc index and probe DRM Atomic + primary plane properties */
					k->drm_crtc_index = 0;
					for (int ci = 0; ci < res->count_crtcs && ci < 32; ci++) {
						if (res->crtcs[ci] == k->drm_crtc_id) {
							k->drm_crtc_index = (uint32_t)ci;
							break;
						}
					}
					if (k->fn_set_client_cap != NULL &&
					    k->fn_get_plane_res != NULL && k->fn_free_plane_res != NULL &&
					    k->fn_get_plane != NULL && k->fn_free_plane != NULL &&
					    k->fn_obj_get_props != NULL && k->fn_free_obj_props != NULL &&
					    k->fn_get_prop != NULL && k->fn_free_prop != NULL &&
					    k->fn_create_prop_blob != NULL && k->fn_destroy_prop_blob != NULL &&
					    k->fn_atomic_alloc != NULL && k->fn_atomic_free != NULL &&
					    k->fn_atomic_add_prop != NULL && k->fn_atomic_commit != NULL) {
						(void)k->fn_set_client_cap(fd, KMS_DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1ULL);
						if (k->fn_set_client_cap(fd, KMS_DRM_CLIENT_CAP_ATOMIC, 1ULL) == 0) {
							/* Connector properties */
							struct kms_drm_obj_props *op = k->fn_obj_get_props(
								fd, k->drm_connector_id, KMS_DRM_MODE_OBJECT_CONNECTOR);
							if (op != NULL) {
								for (uint32_t pi = 0; pi < op->count_props; pi++) {
									struct kms_drm_prop *pr = k->fn_get_prop(fd, op->props[pi]);
									if (pr != NULL) {
										if (strcmp(pr->name, "CRTC_ID") == 0)
											k->prop_conn_crtc_id = pr->prop_id;
										else if (strcmp(pr->name, "vrr_capable") == 0 && op->prop_values[pi] != 0)
											k->cfg.outputs[0].flags |= VENUS_KMS_OUT_VRR_CAPABLE;
										k->fn_free_prop(pr);
									}
								}
								k->fn_free_obj_props(op);
							}
							/* CRTC properties */
							op = k->fn_obj_get_props(fd, k->drm_crtc_id, KMS_DRM_MODE_OBJECT_CRTC);
							if (op != NULL) {
								for (uint32_t pi = 0; pi < op->count_props; pi++) {
									struct kms_drm_prop *pr = k->fn_get_prop(fd, op->props[pi]);
									if (pr != NULL) {
										if (strcmp(pr->name, "ACTIVE") == 0)
											k->prop_crtc_active = pr->prop_id;
										else if (strcmp(pr->name, "MODE_ID") == 0)
											k->prop_crtc_mode_id = pr->prop_id;
										else if (strcmp(pr->name, "VRR_ENABLED") == 0)
											k->prop_crtc_vrr_enabled = pr->prop_id;
										k->fn_free_prop(pr);
									}
								}
								k->fn_free_obj_props(op);
							}
							/* Find primary plane for drm_crtc_index */
							struct kms_drm_plane_res *pres = k->fn_get_plane_res(fd);
							if (pres != NULL) {
								for (uint32_t pl = 0; pl < pres->count_planes && k->drm_primary_plane_id == 0; pl++) {
									struct kms_drm_plane *p = k->fn_get_plane(fd, pres->planes[pl]);
									if (p == NULL)
										continue;
									if (k->drm_crtc_index < 32U &&
									    (p->possible_crtcs & (1U << k->drm_crtc_index)) != 0) {
										struct kms_drm_obj_props *pp = k->fn_obj_get_props(
											fd, p->plane_id, KMS_DRM_MODE_OBJECT_PLANE);
										if (pp != NULL) {
											bool is_primary = false;
											uint32_t p_fb = 0, p_crtc = 0;
											uint32_t p_sx = 0, p_sy = 0, p_sw = 0, p_sh = 0;
											uint32_t p_cx = 0, p_cy = 0, p_cw = 0, p_ch = 0;
											for (uint32_t pi = 0; pi < pp->count_props; pi++) {
												struct kms_drm_prop *pr = k->fn_get_prop(fd, pp->props[pi]);
												if (pr == NULL)
													continue;
												if (strcmp(pr->name, "type") == 0 && pp->prop_values[pi] == 1ULL)
													is_primary = true;
												else if (strcmp(pr->name, "FB_ID") == 0) p_fb = pr->prop_id;
												else if (strcmp(pr->name, "CRTC_ID") == 0) p_crtc = pr->prop_id;
												else if (strcmp(pr->name, "SRC_X") == 0) p_sx = pr->prop_id;
												else if (strcmp(pr->name, "SRC_Y") == 0) p_sy = pr->prop_id;
												else if (strcmp(pr->name, "SRC_W") == 0) p_sw = pr->prop_id;
												else if (strcmp(pr->name, "SRC_H") == 0) p_sh = pr->prop_id;
												else if (strcmp(pr->name, "CRTC_X") == 0) p_cx = pr->prop_id;
												else if (strcmp(pr->name, "CRTC_Y") == 0) p_cy = pr->prop_id;
												else if (strcmp(pr->name, "CRTC_W") == 0) p_cw = pr->prop_id;
												else if (strcmp(pr->name, "CRTC_H") == 0) p_ch = pr->prop_id;
												k->fn_free_prop(pr);
											}
											k->fn_free_obj_props(pp);
											if (is_primary && p_fb && p_crtc && p_sx && p_sy &&
											    p_sw && p_sh && p_cx && p_cy && p_cw && p_ch) {
												k->drm_primary_plane_id = p->plane_id;
												k->prop_plane_fb_id = p_fb;
												k->prop_plane_crtc_id = p_crtc;
												k->prop_plane_src_x = p_sx;
												k->prop_plane_src_y = p_sy;
												k->prop_plane_src_w = p_sw;
												k->prop_plane_src_h = p_sh;
												k->prop_plane_crtc_x = p_cx;
												k->prop_plane_crtc_y = p_cy;
												k->prop_plane_crtc_w = p_cw;
												k->prop_plane_crtc_h = p_ch;
											}
										}
									}
									k->fn_free_plane(p);
								}
								k->fn_free_plane_res(pres);
							}
							if (k->drm_primary_plane_id != 0 &&
							    k->prop_conn_crtc_id != 0 &&
							    k->prop_crtc_active != 0 &&
							    k->prop_crtc_mode_id != 0) {
								k->drm_atomic_ready = true;
							}
						}
					}
					if (fn_get_ver != NULL && fn_free_ver != NULL) {
						struct kms_drm_version *ver = fn_get_ver(fd);
						if (ver != NULL) {
							if (ver->name != NULL && ver->name_len > 0)
								snprintf(k->cfg.driver_name, sizeof(k->cfg.driver_name),
									"%.*s", ver->name_len, ver->name);
							fn_free_ver(ver);
						}
					}
					fprintf(stderr, "venus_guestd: KMS ready on '%s' output[0]='%s' %ux%u (crtc=%u plane=%u conn=%u atomic=%d)\n",
						k->cfg.driver_name, k->cfg.outputs[0].name,
						k->cfg.outputs[0].current_mode.width,
						k->cfg.outputs[0].current_mode.height,
						k->drm_crtc_id, k->drm_primary_plane_id,
						k->drm_connector_id, k->drm_atomic_ready ? 1 : 0);
					break;
				}
				close(fd);
			}
		}
		if (!k->drm_active)
			dlclose(lib);
	}

	/* Probe Linux sysfs hardware backlight (e.g. intel_backlight on eDP) */
	if (k->drm_active) {
		DIR *bdir = opendir("/sys/class/backlight");
		if (bdir != NULL) {
			struct dirent *de;
			while ((de = readdir(bdir)) != NULL) {
				if (de->d_name[0] == '.' || strchr(de->d_name, '/') != NULL)
					continue;
				char mpath[300];
				int mn = snprintf(mpath, sizeof(mpath),
					"/sys/class/backlight/%s/max_brightness", de->d_name);
				if (mn <= 0 || (size_t)mn >= sizeof(mpath))
					continue;
				FILE *mf = fopen(mpath, "r");
				if (mf != NULL) {
					unsigned int maxb = 0;
					if (fscanf(mf, "%u", &maxb) == 1 && maxb > 0) {
						int bn = snprintf(k->backlight_path,
							sizeof(k->backlight_path),
							"/sys/class/backlight/%s/brightness", de->d_name);
						if (bn > 0 && (size_t)bn < sizeof(k->backlight_path)) {
							k->backlight_max = (uint32_t)maxb;
							fprintf(stderr, "venus_guestd: backlight ready '%s' (max=%u)\n",
								de->d_name, maxb);
							fclose(mf);
							break;
						}
						k->backlight_path[0] = '\0';
					}
					fclose(mf);
				}
			}
			closedir(bdir);
		}
	}

	g->kms = k;
}

static void kms_drain_drm_events(struct kms_state *k, int timeout_ms);

static inline bool
kms_drm_flip_pending(struct kms_state *k)
{
	if (k == NULL || !k->drm_flip_pending)
		return false;
	if (k->drm_flip_submit_ns != 0) {
		uint64_t now = monotonic_ns();
		if (now >= k->drm_flip_submit_ns &&
		    now - k->drm_flip_submit_ns >= 50ULL * 1000000ULL) {
			kms_drain_drm_events(k, 0);
			k->drm_flip_pending = false;
			return false;
		}
	}
	return true;
}

static inline int
kms_drm_event_fd(const struct kms_state *k)
{
	return (k != NULL) ? k->drm_fd : -1;
}

static void
kms_drain_drm_events(struct kms_state *k, int timeout_ms)
{
	if (k == NULL || !k->drm_active || k->drm_fd < 0)
		return;
	uint64_t deadline_ns = (timeout_ms > 0)
		? monotonic_ns() + (uint64_t)timeout_ms * 1000000ULL : 0;
	for (;;) {
		int wait_ms = 0;
		if (timeout_ms > 0) {
			uint64_t now = monotonic_ns();
			if (now >= deadline_ns) {
				k->drm_flip_pending = false;
				return;
			}
			uint64_t rem_ms = (deadline_ns - now + 999999ULL) / 1000000ULL;
			wait_ms = (rem_ms > (uint64_t)timeout_ms) ? timeout_ms : (int)rem_ms;
		}
		struct pollfd pfd;
		pfd.fd = k->drm_fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		int prc = poll(&pfd, 1, wait_ms);
		if (prc < 0) {
			if (errno == EINTR)
				continue;
			if (timeout_ms > 0)
				k->drm_flip_pending = false;
			return;
		}
		if (prc == 0 || (pfd.revents & POLLIN) == 0) {
			if (timeout_ms > 0)
				k->drm_flip_pending = false;
			return;
		}
		bool got_flip = false;
		for (;;) {
			uint8_t evbuf[1024];
			ssize_t n = read(k->drm_fd, evbuf, sizeof(evbuf));
			if (n < 0) {
				if (errno == EINTR)
					continue;
				break; /* EAGAIN/EWOULDBLOCK: drained */
			}
			if (n == 0)
				break;
			size_t pos = 0;
			while (pos + sizeof(struct kms_drm_event) <= (size_t)n) {
				struct kms_drm_event ev;
				memcpy(&ev, evbuf + pos, sizeof(ev));
				if (ev.length < sizeof(struct kms_drm_event) ||
				    pos + ev.length > (size_t)n)
					break;
				if (ev.type == KMS_DRM_EVENT_FLIP_COMPLETE &&
				    ev.length >= sizeof(struct kms_drm_event_vblank)) {
					struct kms_drm_event_vblank vb;
					memcpy(&vb, evbuf + pos, sizeof(vb));
					k->drm_flip_pending = false;
					k->vblank_seq = vb.sequence;
					k->last_vblank_ns = (uint64_t)vb.tv_sec * 1000000000ULL
						+ (uint64_t)vb.tv_usec * 1000ULL;
					got_flip = true;
				}
				pos += ev.length;
			}
		}
		if (got_flip || timeout_ms <= 0 || !k->drm_flip_pending)
			return;
	}
}

static void
kms_blank_for_shutdown(struct kms_state *k)
{
	if (k == NULL)
		return;
	/* Turn off panel backlight first so display goes cleanly black */
	if (k->backlight_path[0] != '\0') {
		int bfd = open(k->backlight_path, O_WRONLY | O_CLOEXEC);
		if (bfd >= 0) {
			ssize_t wn = write(bfd, "0\n", 2);
			(void)wn;
			close(bfd);
		}
	}
	/* Disable hardware cursor and CRTC scanout so GPU stops display DMA */
	if (k->drm_active && k->drm_fd >= 0 && k->drm_crtc_id != 0) {
		if (k->drm_flip_pending)
			kms_drain_drm_events(k, 25);
		if (k->fn_set_cursor != NULL)
			(void)k->fn_set_cursor(k->drm_fd, k->drm_crtc_id, 0, 0, 0);
		if (k->drm_atomic_ready && k->fn_atomic_alloc != NULL &&
		    k->fn_atomic_add_prop != NULL && k->fn_atomic_commit != NULL &&
		    k->fn_atomic_free != NULL) {
			void *req = k->fn_atomic_alloc();
			if (req != NULL) {
				(void)k->fn_atomic_add_prop(req, k->drm_primary_plane_id,
					k->prop_plane_fb_id, 0);
				(void)k->fn_atomic_add_prop(req, k->drm_primary_plane_id,
					k->prop_plane_crtc_id, 0);
				(void)k->fn_atomic_add_prop(req, k->drm_connector_id,
					k->prop_conn_crtc_id, 0);
				(void)k->fn_atomic_add_prop(req, k->drm_crtc_id,
					k->prop_crtc_mode_id, 0);
				(void)k->fn_atomic_add_prop(req, k->drm_crtc_id,
					k->prop_crtc_active, 0);
				(void)k->fn_atomic_commit(k->drm_fd, req,
					KMS_DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
				k->fn_atomic_free(req);
				if (k->drm_mode_blob_id != 0 && k->fn_destroy_prop_blob != NULL) {
					(void)k->fn_destroy_prop_blob(k->drm_fd, k->drm_mode_blob_id);
					k->drm_mode_blob_id = 0;
				}
				k->drm_atomic_modeset_done = false;
				k->drm_crtc_set = false;
				return;
			}
		}
		if (k->fn_set_crtc != NULL) {
			(void)k->fn_set_crtc(k->drm_fd, k->drm_crtc_id, 0, 0, 0,
				NULL, 0, NULL);
			k->drm_crtc_set = false;
		}
	}
}

static void
kms_destroy_dmabuf_scanout(struct guestd_state *g, struct kms_state *k)
{
	if (k == NULL)
		return;
	if (k->drm_flip_pending)
		kms_drain_drm_events(k, 25);
	if (g != NULL && g->vk_ready && g->vk.DeviceWaitIdle != NULL)
		g->vk.DeviceWaitIdle(g->vk_device);
	for (uint32_t i = 0; i < KMS_DMABUF_SLOTS; i++) {
		struct kms_dmabuf_slot *s = &k->dmabuf_slots[i];
		if (s->fb_id != 0 && k->drm_fd >= 0 && k->fn_rm_fb != NULL) {
			(void)k->fn_rm_fb(k->drm_fd, s->fb_id);
			s->fb_id = 0;
		}
		if (s->gem_handle != 0 && k->drm_fd >= 0) {
			struct kms_drm_gem_close gc;
			gc.handle = s->gem_handle;
			gc.pad = 0;
			(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_GEM_CLOSE, &gc);
			s->gem_handle = 0;
		}
		if (g != NULL && g->vk_ready) {
			if (s->img != 0 && g->vk.DestroyImage != NULL)
				g->vk.DestroyImage(g->vk_device, s->img, NULL);
			if (s->mem != 0 && g->vk.FreeMemory != NULL)
				g->vk.FreeMemory(g->vk_device, s->mem, NULL);
		}
		memset(s, 0, sizeof(*s));
	}
	if (k->drm_mode_blob_id != 0 && k->drm_fd >= 0 &&
	    k->fn_destroy_prop_blob != NULL) {
		(void)k->fn_destroy_prop_blob(k->drm_fd, k->drm_mode_blob_id);
		k->drm_mode_blob_id = 0;
	}
	k->dmabuf_active = false;
	k->dmabuf_w = 0;
	k->dmabuf_h = 0;
	k->dmabuf_next = 0;
	k->drm_atomic_modeset_done = false;
}

static bool
kms_ensure_dmabuf_scanout(struct guestd_state *g, struct kms_state *k)
{
	if (g == NULL || k == NULL || !k->drm_active || k->drm_fd < 0 ||
	    k->drm_crtc_id == 0 || k->drm_connector_id == 0 ||
	    !g->vk_ready || !g->vk_has_dmabuf_export || k->dmabuf_failed ||
	    k->fn_add_fb2 == NULL || k->fn_prime_fd_to_handle == NULL ||
	    g->vk.GetMemoryFdKHR == NULL || g->vk.GetImageSubresourceLayout == NULL)
		return false;

	uint32_t w = k->drm_cur_mode.hdisplay;
	uint32_t h = k->drm_cur_mode.vdisplay;
	if (w == 0 || h == 0 || w > 8192U || h > 8192U)
		return false;

	if (k->dmabuf_active && k->dmabuf_w == w && k->dmabuf_h == h)
		return true;

	kms_destroy_dmabuf_scanout(g, k);

	struct vk_funcs *vk = &g->vk;
	for (uint32_t i = 0; i < KMS_DMABUF_SLOTS; i++) {
		struct kms_dmabuf_slot *s = &k->dmabuf_slots[i];
		struct VkExternalMemoryImageCreateInfo emi;
		memset(&emi, 0, sizeof(emi));
		emi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
		emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

		struct VkImageCreateInfo ici;
		memset(&ici, 0, sizeof(ici));
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.pNext = &emi;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = VK_FORMAT_B8G8R8A8_UNORM;
		ici.extent.width = w;
		ici.extent.height = h;
		ici.extent.depth = 1;
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_LINEAR;
		ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		if (vk->CreateImage(g->vk_device, &ici, NULL, &s->img) != VK_SUCCESS) {
			fprintf(stderr, "venus_guestd: DMA-BUF CreateImage(%ux%u) failed; using dumb-buffer fallback\n", w, h);
			goto fail;
		}

		struct VkMemoryRequirements mr;
		vk->GetImageMemoryRequirements(g->vk_device, s->img, &mr);
		uint32_t mt = vk_find_memory_type(&g->vk_mem_props, mr.memoryTypeBits,
			VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (mt == UINT32_MAX)
			mt = vk_find_memory_type(&g->vk_mem_props, mr.memoryTypeBits, 0);
		if (mt == UINT32_MAX)
			goto fail;

		struct VkMemoryDedicatedAllocateInfo ded;
		memset(&ded, 0, sizeof(ded));
		ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
		ded.image = s->img;

		struct VkExportMemoryAllocateInfo ema;
		memset(&ema, 0, sizeof(ema));
		ema.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
		ema.pNext = &ded;
		ema.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

		struct VkMemoryAllocateInfo mai;
		memset(&mai, 0, sizeof(mai));
		mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		mai.pNext = &ema;
		mai.allocationSize = mr.size;
		mai.memoryTypeIndex = mt;

		if (vk->AllocateMemory(g->vk_device, &mai, NULL, &s->mem) != VK_SUCCESS ||
		    vk->BindImageMemory(g->vk_device, s->img, s->mem, 0) != VK_SUCCESS) {
			fprintf(stderr, "venus_guestd: DMA-BUF AllocateMemory(%ux%u) failed; using dumb-buffer fallback\n", w, h);
			goto fail;
		}

		struct VkImageSubresource sub;
		sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		sub.mipLevel = 0;
		sub.arrayLayer = 0;
		struct VkSubresourceLayout layout;
		memset(&layout, 0, sizeof(layout));
		vk->GetImageSubresourceLayout(g->vk_device, s->img, &sub, &layout);
		uint64_t needed_bytes = (uint64_t)h * (uint64_t)layout.rowPitch;
		if (layout.rowPitch < (VkDeviceSize)w * 4ULL ||
		    layout.rowPitch > UINT32_MAX || layout.offset > UINT32_MAX ||
		    needed_bytes > mr.size || layout.offset > mr.size - needed_bytes)
			goto fail;
		s->pitch = (uint32_t)layout.rowPitch;
		s->offset = (uint32_t)layout.offset;

		struct VkMemoryGetFdInfoKHR gfi;
		memset(&gfi, 0, sizeof(gfi));
		gfi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
		gfi.memory = s->mem;
		gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
		int dmabuf_fd = -1;
		if (vk->GetMemoryFdKHR(g->vk_device, &gfi, &dmabuf_fd) != VK_SUCCESS ||
		    dmabuf_fd < 0) {
			fprintf(stderr, "venus_guestd: vkGetMemoryFdKHR failed; using dumb-buffer fallback\n");
			goto fail;
		}

		int prc = k->fn_prime_fd_to_handle(k->drm_fd, dmabuf_fd, &s->gem_handle);
		close(dmabuf_fd);
		if (prc != 0 || s->gem_handle == 0) {
			fprintf(stderr, "venus_guestd: drmPrimeFDToHandle failed: %s\n", strerror(errno));
			goto fail;
		}

		uint32_t handles[4] = { s->gem_handle, 0, 0, 0 };
		uint32_t pitches[4] = { s->pitch, 0, 0, 0 };
		uint32_t offsets[4] = { s->offset, 0, 0, 0 };
		if (k->fn_add_fb2(k->drm_fd, w, h, KMS_DRM_FORMAT_XRGB8888,
		    handles, pitches, offsets, &s->fb_id, 0) != 0 || s->fb_id == 0) {
			fprintf(stderr, "venus_guestd: drmModeAddFB2(%ux%u pitch=%u) failed: %s\n",
				w, h, s->pitch, strerror(errno));
			goto fail;
		}
		s->initialized = false;
		s->border_dirty = true;
		s->dirty_full = true;
		s->dirty_valid = false;
	}

	k->dmabuf_w = w;
	k->dmabuf_h = h;
	k->dmabuf_next = 0;
	k->dmabuf_active = true;
	fprintf(stderr, "venus_guestd: Zero-Readback DMA-BUF scanout pool active %ux%u (%u VRAM slots, pitch=%u, atomic=%d)\n",
		w, h, KMS_DMABUF_SLOTS, k->dmabuf_slots[0].pitch, k->drm_atomic_ready ? 1 : 0);
	return true;

fail:
	kms_destroy_dmabuf_scanout(g, k);
	k->dmabuf_failed = true;
	return false;
}

static void kms_update_drm_cursor(struct kms_state *k, bool pixels_changed);

static bool
kms_drm_flip_fb(struct kms_state *k, uint32_t fb_id, bool want_vsync)
{
	if (k == NULL || !k->drm_active || k->drm_fd < 0 || fb_id == 0)
		return false;

	/* Drain any previous in-flight page flip so we pace to hardware VSync */
	if (k->drm_flip_pending)
		kms_drain_drm_events(k, 50);

	if (k->drm_atomic_ready && k->fn_atomic_alloc != NULL &&
	    k->fn_atomic_add_prop != NULL && k->fn_atomic_commit != NULL &&
	    k->fn_atomic_free != NULL) {
		if (!k->drm_atomic_modeset_done) {
			if (k->drm_mode_blob_id != 0 && k->fn_destroy_prop_blob != NULL) {
				(void)k->fn_destroy_prop_blob(k->drm_fd, k->drm_mode_blob_id);
				k->drm_mode_blob_id = 0;
			}
			if (k->fn_create_prop_blob(k->drm_fd, &k->drm_cur_mode,
			    sizeof(k->drm_cur_mode), &k->drm_mode_blob_id) != 0)
				goto legacy_flip;
		}

		void *areq = k->fn_atomic_alloc();
		if (areq == NULL)
			goto legacy_flip;

		uint32_t w = k->dmabuf_w ? k->dmabuf_w : k->drm_cur_mode.hdisplay;
		uint32_t h = k->dmabuf_h ? k->dmabuf_h : k->drm_cur_mode.vdisplay;
		uint32_t flags = 0;
		int add_err = 0;
		if (!k->drm_atomic_modeset_done) {
			flags = KMS_DRM_MODE_ATOMIC_ALLOW_MODESET;
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_connector_id,
				k->prop_conn_crtc_id, k->drm_crtc_id) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_crtc_id,
				k->prop_crtc_mode_id, k->drm_mode_blob_id) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_crtc_id,
				k->prop_crtc_active, 1ULL) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_crtc_id, k->drm_crtc_id) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_src_x, 0) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_src_y, 0) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_src_w, ((uint64_t)w) << 16) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_src_h, ((uint64_t)h) << 16) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_crtc_x, 0) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_crtc_y, 0) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_crtc_w, w) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
				k->prop_plane_crtc_h, h) < 0);
		} else {
			flags = KMS_DRM_MODE_ATOMIC_NONBLOCK | KMS_DRM_MODE_PAGE_FLIP_EVENT;
		}
		if (k->prop_crtc_vrr_enabled != 0) {
			uint64_t vrr = (k->cfg.outputs[0].flags & VENUS_KMS_OUT_VRR_ENABLED) ? 1ULL : 0ULL;
			add_err |= (k->fn_atomic_add_prop(areq, k->drm_crtc_id,
				k->prop_crtc_vrr_enabled, vrr) < 0);
		}
		add_err |= (k->fn_atomic_add_prop(areq, k->drm_primary_plane_id,
			k->prop_plane_fb_id, fb_id) < 0);
		if (add_err != 0) {
			k->fn_atomic_free(areq);
			goto legacy_flip;
		}

		errno = 0;
		int rc = k->fn_atomic_commit(k->drm_fd, areq, flags, NULL);
		int saved_errno = errno;
		k->fn_atomic_free(areq);
		if (rc == 0) {
			bool was_initial = !k->drm_atomic_modeset_done;
			k->drm_atomic_modeset_done = true;
			k->drm_crtc_set = true;
			if ((flags & KMS_DRM_MODE_PAGE_FLIP_EVENT) != 0) {
				/*
				 * Pipelined double-buffering: return immediately after
				 * queuing the non-blocking atomic flip so app_server
				 * composites the next frame in parallel with VBlank.
				 * The next present drains k->drm_flip_pending before
				 * touching the alternate scanout slot (still 60 Hz
				 * hardware VSync paced, zero tearing, zero stalls).
				 */
				k->drm_flip_pending = true;
				k->drm_flip_submit_ns = monotonic_ns();
				(void)want_vsync;
			}
			if (was_initial && k->cursor_visible && k->cursor_w > 0 && k->cursor_h > 0)
				kms_update_drm_cursor(k, true);
			return true;
		}
		if (rc == -EBUSY || (rc < 0 && saved_errno == EBUSY)) {
			kms_drain_drm_events(k, 50);
			return true;
		}
		fprintf(stderr, "venus_guestd: drmModeAtomicCommit failed (rc=%d errno=%d); falling back to legacy KMS\n",
			rc, saved_errno);
		k->drm_atomic_ready = false;
		k->drm_atomic_modeset_done = false;
	}

legacy_flip:
	if (!k->drm_crtc_set && k->fn_set_crtc != NULL) {
		uint32_t conn_id = k->drm_connector_id;
		if (k->fn_set_crtc(k->drm_fd, k->drm_crtc_id, fb_id, 0, 0,
		    &conn_id, 1, &k->drm_cur_mode) == 0) {
			k->drm_crtc_set = true;
			if (k->cursor_visible && k->cursor_w > 0 && k->cursor_h > 0)
				kms_update_drm_cursor(k, true);
			return true;
		}
		return false;
	}
	if (k->fn_page_flip != NULL) {
		int rc = k->fn_page_flip(k->drm_fd, k->drm_crtc_id, fb_id,
			KMS_DRM_MODE_PAGE_FLIP_EVENT, NULL);
		if (rc == 0) {
			k->drm_flip_pending = true;
			k->drm_flip_submit_ns = monotonic_ns();
			(void)want_vsync;
			return true;
		}
	}
	if (k->fn_set_crtc != NULL) {
		uint32_t conn_id = k->drm_connector_id;
		if (k->fn_set_crtc(k->drm_fd, k->drm_crtc_id, fb_id, 0, 0,
		    &conn_id, 1, &k->drm_cur_mode) == 0) {
			k->drm_crtc_set = true;
			return true;
		}
	}
	return false;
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

static inline void
kms_clflush_rect(uint8_t *base, size_t buf_size, uint32_t pitch,
	uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
#if defined(__x86_64__)
	if (base == NULL || buf_size == 0 || w == 0 || h == 0)
		return;
	uintptr_t buf_end = (uintptr_t)base + buf_size;
	for (uint32_t row = 0; row < h; row++) {
		uint64_t row_off = (uint64_t)(y + row) * (uint64_t)pitch
			+ (uint64_t)x * 4ULL;
		uint64_t row_len = (uint64_t)w * 4ULL;
		if (row_off >= buf_size || row_len > buf_size - row_off)
			break;
		uintptr_t p = (uintptr_t)base + (uintptr_t)row_off;
		uintptr_t end = p + (uintptr_t)row_len;
		p &= ~(uintptr_t)63U;
		if (p < (uintptr_t)base)
			p = (uintptr_t)base;
		for (; p < end && p < buf_end; p += 64U)
			__asm__ __volatile__("clflush (%0)" :: "r"(p) : "memory");
	}
	__asm__ __volatile__("mfence" ::: "memory");
#else
	(void)base; (void)buf_size; (void)pitch; (void)x; (void)y; (void)w; (void)h;
#endif
}

static void
kms_destroy_drm_cursor(struct kms_state *k)
{
	if (k == NULL)
		return;
	if (k->drm_cur_ptr != NULL && k->drm_cur_size > 0) {
		munmap(k->drm_cur_ptr, (size_t)k->drm_cur_size);
		k->drm_cur_ptr = NULL;
	}
	if (k->drm_cur_handle != 0 && k->drm_fd >= 0) {
		if (k->fn_set_cursor != NULL && k->drm_crtc_id != 0)
			(void)k->fn_set_cursor(k->drm_fd, k->drm_crtc_id, 0, 0, 0);
		struct kms_drm_destroy_dumb dd;
		dd.handle = k->drm_cur_handle;
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		k->drm_cur_handle = 0;
	}
	k->drm_cur_pitch = 0;
	k->drm_cur_size = 0;
}

static void
kms_destroy_drm_scanout(struct kms_state *k)
{
	if (k == NULL)
		return;
	if (k->drm_fb_ptr != NULL && k->drm_fb_size > 0) {
		munmap(k->drm_fb_ptr, (size_t)k->drm_fb_size);
		k->drm_fb_ptr = NULL;
	}
	if (k->drm_fb_id != 0 && k->drm_fd >= 0 && k->fn_rm_fb != NULL) {
		(void)k->fn_rm_fb(k->drm_fd, k->drm_fb_id);
		k->drm_fb_id = 0;
	}
	if (k->drm_fb_handle != 0 && k->drm_fd >= 0) {
		struct kms_drm_destroy_dumb dd;
		dd.handle = k->drm_fb_handle;
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		k->drm_fb_handle = 0;
	}
	k->drm_fb_pitch = 0;
	k->drm_fb_size = 0;
	k->drm_fb_w = 0;
	k->drm_fb_h = 0;
	k->drm_crtc_set = false;
}

static bool
kms_ensure_drm_scanout(struct kms_state *k)
{
	if (k == NULL || !k->drm_active || k->drm_fd < 0 ||
	    k->drm_crtc_id == 0 || k->drm_connector_id == 0 ||
	    k->fn_add_fb == NULL || k->fn_set_crtc == NULL)
		return false;

	uint32_t w = k->drm_cur_mode.hdisplay;
	uint32_t h = k->drm_cur_mode.vdisplay;
	if (w == 0 || h == 0)
		return false;

	if (k->drm_fb_ptr != NULL && k->drm_fb_w == w && k->drm_fb_h == h)
		return true;

	kms_destroy_drm_scanout(k);

	struct kms_drm_create_dumb creq;
	memset(&creq, 0, sizeof(creq));
	creq.width = w;
	creq.height = h;
	creq.bpp = 32;
	if (ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
		return false;
	if ((uint64_t)creq.pitch < (uint64_t)w * 4ULL ||
	    creq.size < (uint64_t)creq.pitch * (uint64_t)h ||
	    creq.size > (256ULL << 20)) {
		struct kms_drm_destroy_dumb dd = { creq.handle };
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		return false;
	}

	uint32_t fb_id = 0;
	if (k->fn_add_fb(k->drm_fd, w, h, 24, 32, creq.pitch,
	    creq.handle, &fb_id) != 0) {
		struct kms_drm_destroy_dumb dd = { creq.handle };
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		return false;
	}

	struct kms_drm_map_dumb mreq;
	memset(&mreq, 0, sizeof(mreq));
	mreq.handle = creq.handle;
	if (ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
		if (k->fn_rm_fb != NULL)
			(void)k->fn_rm_fb(k->drm_fd, fb_id);
		struct kms_drm_destroy_dumb dd = { creq.handle };
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		return false;
	}

	void *ptr = mmap(NULL, (size_t)creq.size, PROT_READ | PROT_WRITE,
		MAP_SHARED, k->drm_fd, (off_t)mreq.offset);
	if (ptr == MAP_FAILED) {
		if (k->fn_rm_fb != NULL)
			(void)k->fn_rm_fb(k->drm_fd, fb_id);
		struct kms_drm_destroy_dumb dd = { creq.handle };
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		return false;
	}
	memset(ptr, 0, (size_t)creq.size);
	kms_clflush_rect((uint8_t *)ptr, (size_t)creq.size, creq.pitch, 0, 0, w, h);

	uint32_t conn_id = k->drm_connector_id;
	if (k->fn_set_crtc(k->drm_fd, k->drm_crtc_id, fb_id, 0, 0,
	    &conn_id, 1, &k->drm_cur_mode) != 0) {
		fprintf(stderr, "venus_guestd: drmModeSetCrtc(%u, %ux%u) failed: %s\n",
			k->drm_crtc_id, w, h, strerror(errno));
		munmap(ptr, (size_t)creq.size);
		if (k->fn_rm_fb != NULL)
			(void)k->fn_rm_fb(k->drm_fd, fb_id);
		struct kms_drm_destroy_dumb dd = { creq.handle };
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		return false;
	}

	k->drm_fb_handle = creq.handle;
	k->drm_fb_id = fb_id;
	k->drm_fb_pitch = creq.pitch;
	k->drm_fb_size = creq.size;
	k->drm_fb_ptr = (uint8_t *)ptr;
	k->drm_fb_w = w;
	k->drm_fb_h = h;
	k->drm_crtc_set = true;
	fprintf(stderr, "venus_guestd: DRM scanout active %ux%u pitch=%u fb_id=%u crtc=%u\n",
		w, h, creq.pitch, fb_id, k->drm_crtc_id);
	if (k->cursor_visible && k->cursor_w > 0 && k->cursor_h > 0)
		kms_update_drm_cursor(k, true);
	return true;
}

static void
kms_compute_viewport(uint32_t src_w, uint32_t src_h,
	uint32_t dst_w, uint32_t dst_h,
	uint32_t *vp_x, uint32_t *vp_y, uint32_t *vp_w, uint32_t *vp_h)
{
	if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
		*vp_x = 0; *vp_y = 0; *vp_w = dst_w; *vp_h = dst_h;
		return;
	}
	if (src_w == dst_w && src_h == dst_h) {
		*vp_x = 0; *vp_y = 0; *vp_w = dst_w; *vp_h = dst_h;
		return;
	}
	uint32_t vw, vh;
	if ((uint64_t)src_w * (uint64_t)dst_h >= (uint64_t)dst_w * (uint64_t)src_h) {
		vw = dst_w;
		vh = (uint32_t)(((uint64_t)dst_w * (uint64_t)src_h + (src_w / 2U)) / src_w);
		if (vh == 0)
			vh = 1;
		if (vh > dst_h)
			vh = dst_h;
	} else {
		vh = dst_h;
		vw = (uint32_t)(((uint64_t)dst_h * (uint64_t)src_w + (src_h / 2U)) / src_h);
		if (vw == 0)
			vw = 1;
		if (vw > dst_w)
			vw = dst_w;
	}
	*vp_w = vw;
	*vp_h = vh;
	*vp_x = (dst_w - vw) / 2U;
	*vp_y = (dst_h - vh) / 2U;
}

static bool
kms_blit_to_drm_fb(struct kms_state *k, const uint8_t *src_base,
	uint32_t src_w, uint32_t src_h, uint32_t src_stride,
	uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh)
{
	if (k == NULL || k->drm_fb_ptr == NULL || src_base == NULL ||
	    src_w == 0 || src_h == 0 || dw == 0 || dh == 0 ||
	    k->drm_fb_w == 0 || k->drm_fb_h == 0)
		return false;

	uint32_t vp_x = 0, vp_y = 0, vp_w = 0, vp_h = 0;
	kms_compute_viewport(src_w, src_h, k->drm_fb_w, k->drm_fb_h,
		&vp_x, &vp_y, &vp_w, &vp_h);

	uint32_t flush_x = 0, flush_y = 0, flush_w = 0, flush_h = 0;

	if (vp_x == 0 && vp_y == 0 && vp_w == src_w && vp_h == src_h) {
		/* Native 1:1 direct dirty-rect copy */
		if (dx >= k->drm_fb_w || dy >= k->drm_fb_h)
			return false;
		uint32_t copy_w = dw;
		uint32_t copy_h = dh;
		if (copy_w > k->drm_fb_w - dx)
			copy_w = k->drm_fb_w - dx;
		if (copy_h > k->drm_fb_h - dy)
			copy_h = k->drm_fb_h - dy;
		for (uint32_t y = 0; y < copy_h; y++) {
			memcpy(k->drm_fb_ptr + (size_t)(dy + y) * k->drm_fb_pitch + (size_t)dx * 4U,
				src_base + (size_t)(dy + y) * src_stride + (size_t)dx * 4U,
				(size_t)copy_w * 4U);
		}
		flush_x = dx; flush_y = dy; flush_w = copy_w; flush_h = copy_h;
	} else if (vp_w == src_w * 2U && vp_h == src_h * 2U) {
		/* Exact 2x integer Retina HiDPI pixel-doubling fast path */
		uint32_t dst_x = vp_x + dx * 2U;
		uint32_t dst_y = vp_y + dy * 2U;
		uint32_t dst_w = dw * 2U;
		uint32_t dst_h = dh * 2U;
		size_t row_bytes = (size_t)dst_w * 4U;
		for (uint32_t y = 0; y < dh; y++) {
			const uint32_t *srow = (const uint32_t *)(src_base
				+ (size_t)(dy + y) * src_stride + (size_t)dx * 4U);
			uint32_t *drow0 = (uint32_t *)(k->drm_fb_ptr
				+ (size_t)(dst_y + y * 2U) * k->drm_fb_pitch + (size_t)dst_x * 4U);
			uint32_t *drow1 = (uint32_t *)(k->drm_fb_ptr
				+ (size_t)(dst_y + y * 2U + 1U) * k->drm_fb_pitch + (size_t)dst_x * 4U);
			for (uint32_t x = 0; x < dw; x++) {
				uint32_t px = srow[x];
				drow0[x * 2U] = px;
				drow0[x * 2U + 1U] = px;
			}
			memcpy(drow1, drow0, row_bytes);
		}
		flush_x = dst_x; flush_y = dst_y; flush_w = dst_w; flush_h = dst_h;
	} else {
		/* General aspect-preserving scaled dirty-rect blit */
		uint32_t rx0 = (uint32_t)(((uint64_t)dx * vp_w) / src_w);
		uint32_t ry0 = (uint32_t)(((uint64_t)dy * vp_h) / src_h);
		uint32_t rx1 = (uint32_t)(((uint64_t)(dx + dw) * vp_w + src_w - 1U) / src_w);
		uint32_t ry1 = (uint32_t)(((uint64_t)(dy + dh) * vp_h + src_h - 1U) / src_h);
		if (rx1 > vp_w)
			rx1 = vp_w;
		if (ry1 > vp_h)
			ry1 = vp_h;
		if (rx0 >= rx1 || ry0 >= ry1)
			return false;
		uint32_t dst_w = rx1 - rx0;
		uint32_t dst_h = ry1 - ry0;
		uint32_t step_x = (uint32_t)(((uint64_t)src_w << 16) / vp_w);
		size_t row_bytes = (size_t)dst_w * 4U;
		uint32_t prev_sy = UINT32_MAX;
		const uint8_t *prev_drow = NULL;
		for (uint32_t ry = ry0; ry < ry1; ry++) {
			uint32_t sy = (uint32_t)(((uint64_t)ry * src_h) / vp_h);
			if (sy >= src_h)
				sy = src_h - 1U;
			uint8_t *drow_bytes = k->drm_fb_ptr
				+ (size_t)(vp_y + ry) * k->drm_fb_pitch
				+ (size_t)(vp_x + rx0) * 4U;
			if (sy == prev_sy && prev_drow != NULL) {
				memcpy(drow_bytes, prev_drow, row_bytes);
				continue;
			}
			const uint32_t *srow = (const uint32_t *)(src_base + (size_t)sy * src_stride);
			uint32_t *drow = (uint32_t *)drow_bytes;
			uint64_t fx = ((uint64_t)rx0 * ((uint64_t)src_w << 16)) / vp_w;
			for (uint32_t i = 0; i < dst_w; i++) {
				uint32_t sx = (uint32_t)(fx >> 16);
				if (sx >= src_w)
					sx = src_w - 1U;
				drow[i] = srow[sx];
				fx += step_x;
			}
			prev_sy = sy;
			prev_drow = drow_bytes;
		}
		flush_x = vp_x + rx0; flush_y = vp_y + ry0;
		flush_w = dst_w; flush_h = dst_h;
	}

	kms_clflush_rect(k->drm_fb_ptr, (size_t)k->drm_fb_size,
		k->drm_fb_pitch, flush_x, flush_y, flush_w, flush_h);
	if (k->fn_dirty_fb != NULL) {
		uint32_t cx2 = flush_x + flush_w;
		uint32_t cy2 = flush_y + flush_h;
		struct kms_drm_clip_rect clip;
		clip.x1 = (uint16_t)(flush_x <= 65535U ? flush_x : 65535U);
		clip.y1 = (uint16_t)(flush_y <= 65535U ? flush_y : 65535U);
		clip.x2 = (uint16_t)(cx2 <= 65535U ? cx2 : 65535U);
		clip.y2 = (uint16_t)(cy2 <= 65535U ? cy2 : 65535U);
		(void)k->fn_dirty_fb(k->drm_fd, k->drm_fb_id, &clip, 1);
	}
	return true;
}

static void
kms_update_drm_cursor(struct kms_state *k, bool pixels_changed)
{
	if (k == NULL || !k->drm_active || k->drm_fd < 0 ||
	    k->drm_crtc_id == 0 || k->fn_set_cursor == NULL ||
	    k->fn_move_cursor == NULL)
		return;

	if (!k->cursor_visible) {
		(void)k->fn_set_cursor(k->drm_fd, k->drm_crtc_id, 0, 0, 0);
		return;
	}

	if (k->drm_cur_ptr == NULL) {
		struct kms_drm_create_dumb creq;
		memset(&creq, 0, sizeof(creq));
		creq.width = VENUS_KMS_MAX_CURSOR_DIM;
		creq.height = VENUS_KMS_MAX_CURSOR_DIM;
		creq.bpp = 32;
		if (ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
			return;
		if ((uint64_t)creq.pitch < (uint64_t)VENUS_KMS_MAX_CURSOR_DIM * 4ULL ||
		    creq.size < (uint64_t)creq.pitch * (uint64_t)VENUS_KMS_MAX_CURSOR_DIM ||
		    creq.size > (4ULL << 20)) {
			struct kms_drm_destroy_dumb dd = { creq.handle };
			(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
			return;
		}
		struct kms_drm_map_dumb mreq;
		memset(&mreq, 0, sizeof(mreq));
		mreq.handle = creq.handle;
		if (ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
			struct kms_drm_destroy_dumb dd = { creq.handle };
			(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
			return;
		}
		void *ptr = mmap(NULL, (size_t)creq.size, PROT_READ | PROT_WRITE,
			MAP_SHARED, k->drm_fd, (off_t)mreq.offset);
		if (ptr == MAP_FAILED) {
			struct kms_drm_destroy_dumb dd = { creq.handle };
			(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
			return;
		}
		k->drm_cur_handle = creq.handle;
		k->drm_cur_pitch = creq.pitch;
		k->drm_cur_size = creq.size;
		k->drm_cur_ptr = (uint8_t *)ptr;
		pixels_changed = true;
	}

	uint32_t log_w = k->cfg.outputs[0].current_mode.width;
	uint32_t log_h = k->cfg.outputs[0].current_mode.height;
	uint32_t fb_w = k->dmabuf_active ? k->dmabuf_w
		: (k->drm_fb_w ? k->drm_fb_w : k->drm_cur_mode.hdisplay);
	uint32_t fb_h = k->dmabuf_active ? k->dmabuf_h
		: (k->drm_fb_h ? k->drm_fb_h : k->drm_cur_mode.vdisplay);
	if (log_w == 0)
		log_w = fb_w ? fb_w : 1U;
	if (log_h == 0)
		log_h = fb_h ? fb_h : 1U;
	if (fb_w == 0)
		fb_w = log_w;
	if (fb_h == 0)
		fb_h = log_h;

	uint32_t vp_x = 0, vp_y = 0, vp_w = fb_w, vp_h = fb_h;
	kms_compute_viewport(log_w, log_h, fb_w, fb_h, &vp_x, &vp_y, &vp_w, &vp_h);

	uint32_t cw = k->cursor_w <= VENUS_KMS_MAX_CURSOR_DIM ? k->cursor_w : VENUS_KMS_MAX_CURSOR_DIM;
	uint32_t ch = k->cursor_h <= VENUS_KMS_MAX_CURSOR_DIM ? k->cursor_h : VENUS_KMS_MAX_CURSOR_DIM;
	uint32_t dst_cw = cw;
	uint32_t dst_ch = ch;
	if (cw > 0 && ch > 0 && (vp_w != log_w || vp_h != log_h)) {
		dst_cw = (uint32_t)(((uint64_t)cw * vp_w + log_w / 2U) / log_w);
		dst_ch = (uint32_t)(((uint64_t)ch * vp_h + log_h / 2U) / log_h);
		if (dst_cw == 0)
			dst_cw = 1;
		if (dst_ch == 0)
			dst_ch = 1;
		if (dst_cw > VENUS_KMS_MAX_CURSOR_DIM)
			dst_cw = VENUS_KMS_MAX_CURSOR_DIM;
		if (dst_ch > VENUS_KMS_MAX_CURSOR_DIM)
			dst_ch = VENUS_KMS_MAX_CURSOR_DIM;
	}

	if (pixels_changed && cw > 0 && ch > 0) {
		memset(k->drm_cur_ptr, 0, (size_t)k->drm_cur_size);
		if (dst_cw == cw && dst_ch == ch) {
			for (uint32_t y = 0; y < ch; y++) {
				memcpy(k->drm_cur_ptr + (size_t)y * k->drm_cur_pitch,
					k->cursor_pixels + (size_t)y * k->cursor_w * 4U,
					(size_t)cw * 4U);
			}
		} else {
			for (uint32_t y = 0; y < dst_ch; y++) {
				uint32_t sy = (uint32_t)(((uint64_t)y * ch) / dst_ch);
				if (sy >= ch)
					sy = ch - 1U;
				const uint32_t *srow = (const uint32_t *)(k->cursor_pixels
					+ (size_t)sy * k->cursor_w * 4U);
				uint32_t *drow = (uint32_t *)(k->drm_cur_ptr
					+ (size_t)y * k->drm_cur_pitch);
				for (uint32_t x = 0; x < dst_cw; x++) {
					uint32_t sx = (uint32_t)(((uint64_t)x * cw) / dst_cw);
					if (sx >= cw)
						sx = cw - 1U;
					drow[x] = srow[sx];
				}
			}
		}
		kms_clflush_rect(k->drm_cur_ptr, (size_t)k->drm_cur_size,
			k->drm_cur_pitch, 0, 0,
			VENUS_KMS_MAX_CURSOR_DIM, VENUS_KMS_MAX_CURSOR_DIM);
		int crc_rc = k->fn_set_cursor(k->drm_fd, k->drm_crtc_id,
			k->drm_cur_handle, VENUS_KMS_MAX_CURSOR_DIM,
			VENUS_KMS_MAX_CURSOR_DIM);
		if (crc_rc != 0) {
			fprintf(stderr, "venus_guestd: drmModeSetCursor(crtc=%u, handle=%u) failed: %d (%s)\n",
				k->drm_crtc_id, k->drm_cur_handle, crc_rc, strerror(errno));
		}
	}

	int hot_x = k->cursor_hot_x;
	int hot_y = k->cursor_hot_y;
	if (cw > 0 && ch > 0 && (dst_cw != cw || dst_ch != ch)) {
		hot_x = (int)(((int64_t)hot_x * (int64_t)dst_cw) / (int64_t)cw);
		hot_y = (int)(((int64_t)hot_y * (int64_t)dst_ch) / (int64_t)ch);
	}
	int px = (int)vp_x + (int)(((int64_t)k->cursor_x * (int64_t)vp_w) / (int64_t)log_w) - hot_x;
	int py = (int)vp_y + (int)(((int64_t)k->cursor_y * (int64_t)vp_h) / (int64_t)log_h) - hot_y;
	(void)k->fn_move_cursor(k->drm_fd, k->drm_crtc_id, px, py);
}

static void
guestd_kms_destroy(struct guestd_state *g)
{
	struct kms_state *k = g->kms;
	if (k == NULL)
		return;
	kms_destroy_dmabuf_scanout(g, k);
	kms_destroy_vk_resources(g, k);
	kms_destroy_drm_cursor(k);
	kms_destroy_drm_scanout(k);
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
	guestd_kms_worker_wait_idle(g);
	g->kms->cfg.vram_composite_active = g->vk_ready ? 1U : 0U;

	struct venus_msg_header rsp_hdr;
	memset(&rsp_hdr, 0, sizeof(rsp_hdr));
	g->kms->cfg.vram_composite_active = g->vk_ready ? 1U : 0U;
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
	guestd_kms_worker_wait_idle(g);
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
		struct kms_drm_mode_info prev_mode = g->kms->drm_cur_mode;
		bool matched = false;
		for (uint32_t i = 0; i < o->mode_count && i < VENUS_KMS_MAX_MODES; i++) {
			if (o->modes[i].width == cmd.width && o->modes[i].height == cmd.height &&
			    (cmd.refresh_mhz == 0 || o->modes[i].refresh_mhz == cmd.refresh_mhz)) {
				o->current_mode = o->modes[i];
				if (cmd.output_id == 0 && g->kms->drm_mode_count > 0) {
					if (i < g->kms->drm_mode_count)
						g->kms->drm_cur_mode = g->kms->drm_modes[i];
					else
						g->kms->drm_cur_mode = g->kms->drm_modes[0];
				}
				matched = true;
				break;
			}
		}
		if (!matched) {
			o->current_mode.width = cmd.width;
			o->current_mode.height = cmd.height;
			o->current_mode.refresh_mhz = cmd.refresh_mhz ? cmd.refresh_mhz : 60000U;
			if (cmd.output_id == 0 && g->kms->drm_mode_count > 0)
				g->kms->drm_cur_mode = g->kms->drm_modes[0];
		}
		if (cmd.output_id == 0 &&
		    memcmp(&prev_mode, &g->kms->drm_cur_mode, sizeof(prev_mode)) != 0) {
			g->kms->drm_atomic_modeset_done = false;
			g->kms->drm_crtc_set = false;
		}
		g->kms->scanout_initialized = false;
		g->kms->vk_scanout_dirty = true;
		for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++) {
			g->kms->dmabuf_slots[si].border_dirty = true;
			kms_slot_mark_full(&g->kms->dmabuf_slots[si]);
		}
		if (cmd.output_id == 0 && g->kms->drm_active) {
			if (g->kms->drm_fb_ptr != NULL && g->kms->drm_fb_size > 0) {
				memset(g->kms->drm_fb_ptr, 0, (size_t)g->kms->drm_fb_size);
				kms_clflush_rect(g->kms->drm_fb_ptr, (size_t)g->kms->drm_fb_size,
					g->kms->drm_fb_pitch, 0, 0,
					g->kms->drm_fb_w, g->kms->drm_fb_h);
			}
			kms_update_drm_cursor(g->kms, true);
		}
	}
	if (cmd.dpms_state != 0)
		o->dpms_state = cmd.dpms_state;
	if (cmd.vrr_enable == 1U && (o->flags & VENUS_KMS_OUT_VRR_CAPABLE) != 0)
		o->flags |= VENUS_KMS_OUT_VRR_ENABLED;
	else if (cmd.vrr_enable == 0U)
		o->flags &= ~VENUS_KMS_OUT_VRR_ENABLED;

	if (cmd.brightness_milli >= 1U && cmd.brightness_milli <= 1001U &&
	    g->kms->backlight_max > 0 && g->kms->backlight_path[0] != '\0') {
		uint32_t permille = cmd.brightness_milli - 1U;
		uint32_t level = (uint32_t)(((uint64_t)permille * g->kms->backlight_max + 500ULL) / 1000ULL);
		if (level > g->kms->backlight_max)
			level = g->kms->backlight_max;
		int bfd = open(g->kms->backlight_path, O_WRONLY | O_CLOEXEC);
		if (bfd >= 0) {
			char lbuf[32];
			int ln = snprintf(lbuf, sizeof(lbuf), "%u\n", level);
			if (ln > 0 && (size_t)ln < sizeof(lbuf)) {
				ssize_t wn = write(bfd, lbuf, (size_t)ln);
				(void)wn;
			}
			close(bfd);
		}
	}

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
	guestd_kms_worker_wait_idle(g);
	struct venus_cmd_kms_set_cursor cmd;
	memcpy(&cmd, payload, sizeof(cmd));
	if (cmd.output_id >= g->kms->cfg.output_count) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct kms_state *k = g->kms;
	bool was_visible = k->cursor_visible;
	k->cursor_visible = (cmd.visible != 0);
	k->cursor_x = cmd.x;
	k->cursor_y = cmd.y;
	bool pixels_changed = false;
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
		k->cursor_hot_x = cmd.hot_x;
		k->cursor_hot_y = cmd.hot_y;
		pixels_changed = true;
	}
	if (k->drm_active && cmd.output_id == 0)
		kms_update_drm_cursor(k, pixels_changed || (!was_visible && k->cursor_visible));
	send_generic_reply(g, req, VENUS_OK);
}

static void
guestd_kms_present_frame_exec(struct guestd_state *g,
	const struct venus_msg_header *req,
	const struct venus_cmd_kms_present_frame *cmd_in)
{
	struct kms_state *k = g->kms;
	struct venus_cmd_kms_present_frame cmd = *cmd_in;
	const uint8_t *ch0_shm = g->channels[0].shm_base;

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

	if (g->loopback && g->test_kms_delay_ms > 0)
		usleep((useconds_t)g->test_kms_delay_ms * 1000U);
	uint32_t overlays_done = 0;
	uint32_t used_gpu = 0;
	uint32_t crc = 0;
	bool drm_flipped = false;

	bool dmabuf_ready = (k->drm_active && cmd.output_id == 0 &&
	    (cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) == 0)
		? kms_ensure_dmabuf_scanout(g, k) : false;
	bool drm_ready = (!dmabuf_ready && k->drm_active && cmd.output_id == 0)
		? kms_ensure_drm_scanout(k) : false;
	bool want_readback_to_drm = (drm_ready && cmd.overlay_count > 0);

	/*
	 * Fallback direct 2D dumb-buffer scanout path when DMA-BUF zero-readback
	 * is unavailable (e.g., software lavapipe or non-PRIME DRM drivers).
	 */
	if (!dmabuf_ready && drm_ready && cmd.overlay_count == 0 &&
	    (cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) == 0) {
		if (!k->scanout_initialized) {
			dx = 0; dy = 0;
			dw = cmd.desktop_width;
			dh = cmd.desktop_height;
		}
		const uint8_t *shm_src = ch0_shm + cmd.desktop_shm_offset;
		drm_flipped = kms_blit_to_drm_fb(k, shm_src,
			cmd.desktop_width, cmd.desktop_height, cmd.desktop_stride,
			dx, dy, dw, dh);
		k->scanout_initialized = true;
		k->vk_scanout_dirty = true;
	} else if (kms_ensure_vk_targets(g, k, cmd.desktop_width, cmd.desktop_height)) {
		struct vk_funcs *vk = &g->vk;
		struct kms_dmabuf_slot *flip_slot = dmabuf_ready
			? &k->dmabuf_slots[k->dmabuf_next] : NULL;
		/* If scanout image was just allocated or skipped by 2D fast path, upload full 2D desktop */
		if (!k->scanout_initialized || k->vk_scanout_dirty) {
			dx = 0; dy = 0;
			dw = cmd.desktop_width;
			dh = cmd.desktop_height;
			for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++)
				kms_slot_mark_full(&k->dmabuf_slots[si]);
		}
		/*
		 * Copy dirty rect from BAR2 SHM -> staging buffer BEFORE waiting on
		 * the previous frame's VBlank so the CPU copy overlaps VBlank for free.
		 */
		const uint8_t *shm_src = ch0_shm + cmd.desktop_shm_offset;
		uint8_t *stg_dst = (uint8_t *)k->stg_ptr;
		for (uint32_t y = 0; y < dh; y++) {
			memcpy(stg_dst + (size_t)y * dw * 4U,
				shm_src + (size_t)(dy + y) * cmd.desktop_stride + (size_t)dx * 4U,
				(size_t)dw * 4U);
		}
		/*
		 * Wait for any in-flight page flip to finish BEFORE the GPU writes
		 * into flip_slot so we never overwrite a buffer still being scanned out.
		 */
		if (flip_slot != NULL && k->drm_flip_pending)
			kms_drain_drm_events(k, 50);

		/* Record updated desktop dirty rect across all scanout slots */
		if (flip_slot != NULL) {
			bool ov_geom_changed = (cmd.overlay_count != k->last_overlay_count);
			if (!ov_geom_changed) {
				for (uint32_t oi = 0; oi < cmd.overlay_count; oi++) {
					if (cmd.overlays[oi].dst_x != k->last_ov_x[oi] ||
					    cmd.overlays[oi].dst_y != k->last_ov_y[oi] ||
					    cmd.overlays[oi].dst_w != k->last_ov_w[oi] ||
					    cmd.overlays[oi].dst_h != k->last_ov_h[oi]) {
						ov_geom_changed = true;
						break;
					}
				}
			}
			for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++) {
				if (ov_geom_changed) {
					kms_slot_mark_full(&k->dmabuf_slots[si]);
				} else {
					kms_slot_mark_dirty(&k->dmabuf_slots[si], dx, dy, dw, dh);
					for (uint32_t oi = 0; oi < cmd.overlay_count; oi++) {
						int64_t ox0 = (int64_t)cmd.overlays[oi].dst_x;
						int64_t oy0 = (int64_t)cmd.overlays[oi].dst_y;
						int64_t ox1 = ox0 + (int64_t)cmd.overlays[oi].dst_w;
						int64_t oy1 = oy0 + (int64_t)cmd.overlays[oi].dst_h;
						if (ox0 < 0) ox0 = 0;
						if (oy0 < 0) oy0 = 0;
						if (ox1 > (int64_t)cmd.desktop_width)
							ox1 = (int64_t)cmd.desktop_width;
						if (oy1 > (int64_t)cmd.desktop_height)
							oy1 = (int64_t)cmd.desktop_height;
						if (ox0 < ox1 && oy0 < oy1) {
							kms_slot_mark_dirty(&k->dmabuf_slots[si],
								(uint32_t)ox0, (uint32_t)oy0,
								(uint32_t)(ox1 - ox0), (uint32_t)(oy1 - oy0));
						}
					}
				}
			}
			k->last_overlay_count = cmd.overlay_count;
			for (uint32_t oi = 0; oi < cmd.overlay_count && oi < VENUS_KMS_MAX_OVERLAYS; oi++) {
				k->last_ov_x[oi] = cmd.overlays[oi].dst_x;
				k->last_ov_y[oi] = cmd.overlays[oi].dst_y;
				k->last_ov_w[oi] = cmd.overlays[oi].dst_w;
				k->last_ov_h[oi] = cmd.overlays[oi].dst_h;
			}
		}

		pthread_mutex_lock(&g->vk_lock);
		bool had_in_flight = guestd_vk_has_in_flight(g);
		VkCommandBuffer cb = NULL;
		VkResult vr = guestd_vk_begin_reusable(g, &cb);
		if (vr == VK_SUCCESS) {
			if (had_in_flight) {
				struct VkMemoryBarrier mb;
				memset(&mb, 0, sizeof(mb));
				mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
				mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | 0x100U;
				mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				vk->CmdPipelineBarrier(cb,
					0x400U | VK_PIPELINE_STAGE_TRANSFER_BIT,
					VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
					1, &mb, 0, NULL, 0, NULL);
			}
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
			if (vk->CmdBlitImage != NULL) {
				for (uint32_t i = 0; i < cmd.overlay_count; i++) {
					const struct venus_kms_overlay_rect *ov = &cmd.overlays[i];
					if (ov->dst_w == 0 || ov->dst_h == 0)
						continue;

					VkImage src_img = 0;
					uint32_t src_img_w = 0, src_img_h = 0;
					int src_img_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

					if ((ov->flags & VENUS_KMS_OVERLAY_SRC_SCANOUT_TOKEN) != 0) {
						VkBuffer copy_vk_buf = 0;
						VkImage copy_vk_img = 0;
						uint32_t copy_w = 0, copy_h = 0, copy_row_pixels = 0;
						VkDeviceSize copy_buf_off = 0;

						struct guest_blob_entry *sb =
							guestd_find_scanout_blob(g, ov->vk_image_id);
						if (sb != NULL && sb->scanout_vk_buf != 0 &&
						    sb->scanout_vk_img != 0 &&
						    sb->scanout_width > 0 && sb->scanout_height > 0) {
							copy_vk_buf = sb->scanout_vk_buf;
							copy_vk_img = sb->scanout_vk_img;
							copy_w = sb->scanout_width;
							copy_h = sb->scanout_height;
							copy_row_pixels = sb->scanout_stride / 4U;
							copy_buf_off = sb->scanout_offset;
							if (sb->scanout_shm_map != NULL &&
							    sb->scanout_vk_buf_ptr != NULL) {
								/* SHM fallback (e.g. llvmpipe TDD) */
								const uint8_t *sp = (const uint8_t *)sb->scanout_shm_map
									+ sb->scanout_offset;
								uint8_t *dp = (uint8_t *)sb->scanout_vk_buf_ptr;
								size_t rb = (size_t)sb->scanout_width * 4U;
								for (uint32_t y = 0; y < sb->scanout_height; y++) {
									memcpy(dp + (size_t)y * rb,
										sp + (size_t)y * sb->scanout_stride, rb);
								}
								copy_row_pixels = sb->scanout_width;
								copy_buf_off = 0;
							}
						} else {
							uint32_t vstride = 0;
							if (!guestd_video_find_scanout(g, ov->vk_image_id,
							    &copy_vk_buf, &copy_vk_img, &copy_w, &copy_h,
							    &vstride))
								continue;
							copy_row_pixels = vstride / 4U;
							copy_buf_off = 0;
						}

						struct VkImageMemoryBarrier oimb;
						memset(&oimb, 0, sizeof(oimb));
						oimb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
						oimb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
						oimb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
						oimb.image = copy_vk_img;
						oimb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
						oimb.subresourceRange.levelCount = 1;
						oimb.subresourceRange.layerCount = 1;

						if (copy_vk_buf != 0) {
							oimb.srcAccessMask = 0;
							oimb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
							oimb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
							oimb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
							vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
								VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &oimb);

							struct VkBufferImageCopy oreg;
							memset(&oreg, 0, sizeof(oreg));
							oreg.bufferOffset = copy_buf_off;
							oreg.bufferRowLength = copy_row_pixels;
							oreg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
							oreg.imageSubresource.layerCount = 1;
							oreg.imageExtent.width = copy_w;
							oreg.imageExtent.height = copy_h;
							oreg.imageExtent.depth = 1;
							vk->CmdCopyBufferToImage(cb, copy_vk_buf,
								copy_vk_img,
								VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &oreg);

							oimb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
							oimb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
							oimb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
							oimb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
							vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
								VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &oimb);
						} else {
							/* Zero-copy imported DMA-BUF VkImage from VA-API VPP */
							oimb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
							oimb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
							oimb.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
							oimb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
							vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
								VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &oimb);
							src_img_layout = VK_IMAGE_LAYOUT_GENERAL;
						}

						src_img = copy_vk_img;
						src_img_w = copy_w;
						src_img_h = copy_h;
					} else if ((ov->flags & VENUS_KMS_OVERLAY_SRC_VRAM_VK) != 0) {
						struct rvk_img_entry *im = guestd_find_overlay_img(
							g, ov->owner_ch, ov->vk_image_id);
						if (im == NULL || im->width == 0 || im->height == 0)
							continue;
						src_img = im->handle;
						src_img_w = im->width;
						src_img_h = im->height;
					} else {
						continue;
					}

					uint32_t u_sx1 = (ov->src_w != 0 && ov->src_w < src_img_w)
						? ov->src_w : src_img_w;
					uint32_t u_sy1 = (ov->src_h != 0 && ov->src_h < src_img_h)
						? ov->src_h : src_img_h;
					if (u_sx1 == 0 || u_sy1 == 0 ||
					    u_sx1 > INT32_MAX || u_sy1 > INT32_MAX)
						continue;
					int32_t sx1 = (int32_t)u_sx1;
					int32_t sy1 = (int32_t)u_sy1;

					int64_t dx0_64 = (int64_t)ov->dst_x;
					int64_t dy0_64 = (int64_t)ov->dst_y;
					int64_t dx1_64 = dx0_64 + (int64_t)ov->dst_w;
					int64_t dy1_64 = dy0_64 + (int64_t)ov->dst_h;
					if (dx0_64 < 0) dx0_64 = 0;
					if (dy0_64 < 0) dy0_64 = 0;
					if (dx1_64 > (int64_t)cmd.desktop_width)
						dx1_64 = (int64_t)cmd.desktop_width;
					if (dy1_64 > (int64_t)cmd.desktop_height)
						dy1_64 = (int64_t)cmd.desktop_height;
					if (dx0_64 >= dx1_64 || dy0_64 >= dy1_64)
						continue;
					int32_t dx0 = (int32_t)dx0_64;
					int32_t dy0 = (int32_t)dy0_64;
					int32_t dx1 = (int32_t)dx1_64;
					int32_t dy1 = (int32_t)dy1_64;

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

					int ov_filter = ((uint32_t)(dx1 - dx0) == (uint32_t)sx1 &&
						(uint32_t)(dy1 - dy0) == (uint32_t)sy1)
						? 0 /* VK_FILTER_NEAREST */ : 1 /* VK_FILTER_LINEAR */;
					vk->CmdBlitImage(cb, src_img,
						src_img_layout,
						k->scanout_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						1, &blit, ov_filter);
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

			/*
			 * 3. Zero-Readback VRAM -> DMA-BUF scanout blit with GPU scaling:
			 *    scales k->scanout_img directly onto the next double-buffered
			 *    VRAM DMA-BUF scanout slot (nearest for crisp 1x/2x Retina,
			 *    linear for fractional aspect-preserving resolutions).
			 */
			if (flip_slot != NULL && vk->CmdBlitImage != NULL) {
				uint32_t vp_x = 0, vp_y = 0, vp_w = k->dmabuf_w, vp_h = k->dmabuf_h;
				kms_compute_viewport(cmd.desktop_width, cmd.desktop_height,
					k->dmabuf_w, k->dmabuf_h, &vp_x, &vp_y, &vp_w, &vp_h);

				memset(&imb, 0, sizeof(imb));
				imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				imb.srcAccessMask = 0;
				imb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				imb.oldLayout = flip_slot->initialized
					? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
				imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				imb.image = flip_slot->img;
				imb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				imb.subresourceRange.levelCount = 1;
				imb.subresourceRange.layerCount = 1;
				vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
					VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);

				if ((!flip_slot->initialized ||
				     (flip_slot->border_dirty &&
				      (vp_x > 0 || vp_y > 0 || vp_w < k->dmabuf_w || vp_h < k->dmabuf_h))) &&
				    vk->CmdClearColorImage != NULL) {
					union VkClearColorValue black;
					memset(&black, 0, sizeof(black));
					black.float32[3] = 1.0f;
					struct VkImageSubresourceRange rng;
					memset(&rng, 0, sizeof(rng));
					rng.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					rng.levelCount = 1;
					rng.layerCount = 1;
					vk->CmdClearColorImage(cb, flip_slot->img,
						VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
					/* Serialize clear before blit into same image (WAW hazard) */
					memset(&imb, 0, sizeof(imb));
					imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
					imb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					imb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					imb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
					imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
					imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					imb.image = flip_slot->img;
					imb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					imb.subresourceRange.levelCount = 1;
					imb.subresourceRange.layerCount = 1;
					vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
						VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);
					flip_slot->border_dirty = false;
				}

				bool exact_1x = (vp_x == 0 && vp_y == 0 &&
				    vp_w == cmd.desktop_width && vp_h == cmd.desktop_height &&
				    vp_w == k->dmabuf_w && vp_h == k->dmabuf_h);
				bool exact_2x = (vp_w == cmd.desktop_width * 2U &&
				    vp_h == cmd.desktop_height * 2U);
				uint32_t ux = 0, uy = 0;
				uint32_t uw = cmd.desktop_width, uh = cmd.desktop_height;
				if (!flip_slot->dirty_full && flip_slot->dirty_valid &&
				    (exact_1x || exact_2x)) {
					ux = flip_slot->dirty_x;
					uy = flip_slot->dirty_y;
					uw = flip_slot->dirty_w;
					uh = flip_slot->dirty_h;
					if (ux >= cmd.desktop_width || uy >= cmd.desktop_height) {
						ux = 0; uy = 0;
						uw = cmd.desktop_width; uh = cmd.desktop_height;
					} else {
						if (uw > cmd.desktop_width - ux)
							uw = cmd.desktop_width - ux;
						if (uh > cmd.desktop_height - uy)
							uh = cmd.desktop_height - uy;
					}
				}

				if (exact_1x && vk->CmdCopyImage != NULL) {
					struct VkImageCopy icopy;
					memset(&icopy, 0, sizeof(icopy));
					icopy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					icopy.srcSubresource.layerCount = 1;
					icopy.srcOffset.x = (int32_t)ux;
					icopy.srcOffset.y = (int32_t)uy;
					icopy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					icopy.dstSubresource.layerCount = 1;
					icopy.dstOffset.x = (int32_t)ux;
					icopy.dstOffset.y = (int32_t)uy;
					icopy.extent.width = uw;
					icopy.extent.height = uh;
					icopy.extent.depth = 1;
					vk->CmdCopyImage(cb, k->scanout_img,
						VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
						flip_slot->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						1, &icopy);
				} else {
					int filter = (exact_1x || exact_2x)
						? 0 /* VK_FILTER_NEAREST */ : 1 /* VK_FILTER_LINEAR */;
					struct VkImageBlit sblit;
					memset(&sblit, 0, sizeof(sblit));
					sblit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					sblit.srcSubresource.layerCount = 1;
					sblit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					sblit.dstSubresource.layerCount = 1;
					if (exact_2x && !flip_slot->dirty_full && flip_slot->dirty_valid) {
						sblit.srcOffsets[0].x = (int32_t)ux;
						sblit.srcOffsets[0].y = (int32_t)uy;
						sblit.srcOffsets[1].x = (int32_t)(ux + uw);
						sblit.srcOffsets[1].y = (int32_t)(uy + uh);
						sblit.srcOffsets[1].z = 1;
						sblit.dstOffsets[0].x = (int32_t)(vp_x + ux * 2U);
						sblit.dstOffsets[0].y = (int32_t)(vp_y + uy * 2U);
						sblit.dstOffsets[1].x = (int32_t)(vp_x + (ux + uw) * 2U);
						sblit.dstOffsets[1].y = (int32_t)(vp_y + (uy + uh) * 2U);
						sblit.dstOffsets[1].z = 1;
					} else {
						sblit.srcOffsets[1].x = (int32_t)cmd.desktop_width;
						sblit.srcOffsets[1].y = (int32_t)cmd.desktop_height;
						sblit.srcOffsets[1].z = 1;
						sblit.dstOffsets[0].x = (int32_t)vp_x;
						sblit.dstOffsets[0].y = (int32_t)vp_y;
						sblit.dstOffsets[1].x = (int32_t)(vp_x + vp_w);
						sblit.dstOffsets[1].y = (int32_t)(vp_y + vp_h);
						sblit.dstOffsets[1].z = 1;
					}
					vk->CmdBlitImage(cb, k->scanout_img,
						VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
						flip_slot->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						1, &sblit, filter);
				}

				/* Flush GPU writes into GENERAL layout for display engine DMA */
				memset(&imb, 0, sizeof(imb));
				imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				imb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				imb.dstAccessMask = 0;
				imb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				imb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
				imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				imb.image = flip_slot->img;
				imb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				imb.subresourceRange.levelCount = 1;
				imb.subresourceRange.layerCount = 1;
				vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
					VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &imb);
			}

			/* Optional verification readback or DRM dumb-buffer scanout transfer */
			if ((cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) != 0 ||
			    want_readback_to_drm) {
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
		if (vr == VK_SUCCESS)
			vr = guestd_vk_submit_reusable(g);
		pthread_mutex_unlock(&g->vk_lock);

		if (vr == VK_SUCCESS) {
			k->scanout_initialized = true;
			k->vk_scanout_dirty = false;
			used_gpu = 1U;
			if (flip_slot != NULL) {
				flip_slot->initialized = true;
				flip_slot->dirty_full = false;
				flip_slot->dirty_valid = false;
				bool want_vsync = (cmd.flags & VENUS_KMS_PRESENT_VSYNC) != 0;
				drm_flipped = kms_drm_flip_fb(k, flip_slot->fb_id, want_vsync);
				if (drm_flipped) {
					k->dmabuf_next = (k->dmabuf_next + 1U) % KMS_DMABUF_SLOTS;
				} else {
					fprintf(stderr, "venus_guestd: DMA-BUF page flip failed; switching to dumb-buffer fallback\n");
					kms_destroy_dmabuf_scanout(g, k);
					k->dmabuf_failed = true;
					k->vk_scanout_dirty = true;
				}
			} else if (want_readback_to_drm && k->stg_ptr != NULL && k->drm_fb_ptr != NULL) {
				drm_flipped = kms_blit_to_drm_fb(k, (const uint8_t *)k->stg_ptr,
					cmd.desktop_width, cmd.desktop_height,
					cmd.desktop_width * 4U,
					0, 0, cmd.desktop_width, cmd.desktop_height);
			}
			if ((cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) != 0) {
				VkDeviceSize fb_bytes = (VkDeviceSize)cmd.desktop_width
					* (VkDeviceSize)cmd.desktop_height * 4ULL;
				crc = venus_crc32(k->stg_ptr, (size_t)fb_bytes);
				if (cmd.readback_shm_offset != 0 &&
				    guestd_shm_range_valid_ch(g, 0, cmd.readback_shm_offset, fb_bytes)) {
					memcpy(g->channels[0].shm_base + cmd.readback_shm_offset,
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
	rsp.vblank_time_ns = (k->last_vblank_ns != 0) ? k->last_vblank_ns : t1;
	rsp.composited_crc32 = crc;
	rsp.overlays_composited = overlays_done;
	rsp.used_vram_gpu = used_gpu;
	rsp.drm_flipped = drm_flipped ? 1U : 0U;

	guestd_push_g2h_ch(g, 0, &rsp_hdr, &rsp, sizeof(rsp));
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
	guestd_kms_worker_wait_idle(g);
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
	    !guestd_shm_range_valid_ch(g, 0, cmd.desktop_shm_offset, total_shm)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	/*
	 * Offload standard 2D presents and Mode-B scanout-token overlays (whose
	 * scanout Vk objects are synchronized via g->vk_lock + wait_idle on
	 * teardown) onto the dedicated KMS worker thread so 60 Hz VBlank waits
	 * never stall 3D client channels (ch1..ch15). Legacy SRC_VRAM_VK overlays
	 * access cross-channel rvk state on the main thread, so drain the worker
	 * first before running synchronously to avoid racing on kms_state.
	 */
	bool can_offload = true;
	for (uint32_t i = 0; i < cmd.overlay_count; i++) {
		if ((cmd.overlays[i].flags & VENUS_KMS_OVERLAY_SRC_VRAM_VK) != 0) {
			can_offload = false;
			break;
		}
	}
	if (can_offload && guestd_kms_worker_submit(g, req, &cmd))
		return;

	guestd_kms_worker_wait_idle(g);
	guestd_kms_present_frame_exec(g, req, &cmd);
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
	guestd_kms_worker_wait_idle(g);
	struct venus_cmd_power_state cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	uint64_t t0 = monotonic_ns();
	if (cmd.command == VENUS_POWER_CMD_SUSPEND) {
		if (g->kms->drm_flip_pending)
			kms_drain_drm_events(g->kms, 25);
		if (g->vk_ready && g->vk.DeviceWaitIdle != NULL)
			g->vk.DeviceWaitIdle(g->vk_device);
		g->kms->suspended = true;
	} else if (cmd.command == VENUS_POWER_CMD_RESUME) {
		g->kms->suspended = false;
		g->kms->scanout_initialized = false;
		g->kms->vk_scanout_dirty = true;
		g->kms->drm_atomic_modeset_done = false;
		g->kms->drm_crtc_set = false;
		for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++) {
			g->kms->dmabuf_slots[si].border_dirty = true;
			kms_slot_mark_full(&g->kms->dmabuf_slots[si]);
		}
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
