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
 * via Linux DRM/KMS across up to VENUS_KMS_MAX_OUTPUTS independent CRTCs
 * with live netlink KOBJECT_UEVENT hotplug detection (or virtual Mode-B
 * scanout when headless/loopback).
 */

#ifndef _VENUS_GUESTD_KMS_H_
#define _VENUS_GUESTD_KMS_H_

#include <graphics/venus/venus_kms_wire.h>
#include <dirent.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <linux/netlink.h>
#endif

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
#define KMS_DRM_FORMAT_XRGB2101010		0x30335258U
#define KMS_VK_FORMAT_A2R10G10B10_UNORM_PACK32	58
#define KMS_DMABUF_SLOTS			2U

/* Linux DRM UAPI color management & HDR metadata structs */
struct kms_drm_color_lut {
	uint16_t red;
	uint16_t green;
	uint16_t blue;
	uint16_t reserved;
};

struct kms_drm_color_ctm {
	uint64_t matrix[9];
};

struct kms_drm_hdr_metadata_infoframe {
	uint8_t eotf;
	uint8_t metadata_type;
	struct {
		uint16_t x, y;
	} display_primaries[3];
	struct {
		uint16_t x, y;
	} white_point;
	uint16_t max_display_mastering_luminance;
	uint16_t min_display_mastering_luminance;
	uint16_t max_cll;
	uint16_t max_fall;
};

struct kms_drm_hdr_output_metadata {
	uint32_t metadata_type; /* 0 = HDMI_STATIC_METADATA_TYPE1 */
	union {
		struct kms_drm_hdr_metadata_infoframe hdmi_metadata_type1;
	};
};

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

/* Per-output independent CRTC / plane / DMA-BUF / cursor / Vulkan state */
struct kms_output {
	bool active;
	bool connected;
	bool has_independent_client;
	uint32_t output_id;

	/* Live DRM/KMS scanout state */
	uint32_t drm_connector_id;
	uint32_t drm_crtc_id;
	uint32_t drm_crtc_index;
	uint32_t drm_primary_plane_id;
	uint32_t drm_mode_count;
	struct kms_drm_mode_info drm_modes[VENUS_KMS_MAX_MODES];
	struct kms_drm_mode_info drm_cur_mode;

	/* DRM Atomic property IDs (0 if unavailable) */
	bool drm_atomic_ready;
	uint32_t prop_conn_crtc_id;
	uint32_t prop_conn_hdr_metadata;
	uint32_t prop_conn_colorspace;
	uint32_t prop_crtc_active;
	uint32_t prop_crtc_mode_id;
	uint32_t prop_crtc_vrr_enabled;
	uint32_t prop_crtc_gamma_lut;
	uint32_t prop_crtc_ctm;
	uint32_t gamma_lut_size;
	uint32_t drm_gamma_blob_id;
	uint32_t drm_ctm_blob_id;
	uint32_t drm_hdr_blob_id;
	uint32_t color_temp_k;
	uint32_t gamma_x1000;
	bool has_custom_lut;
	bool has_ctm;
	bool color_dirty;
	bool want_10bit;
	bool dmabuf_10bit;
	uint64_t color_ctm[9];
	struct venus_kms_hdr_metadata hdr_meta;
	struct venus_kms_gamma_entry custom_lut[VENUS_KMS_GAMMA_LUT_ENTRIES];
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

	/* Dumb-buffer scanout fallback */
	uint32_t drm_fb_handle;
	uint32_t drm_fb_id;
	uint32_t drm_fb_pitch;
	uint64_t drm_fb_size;
	uint8_t *drm_fb_ptr;
	uint32_t drm_fb_w;
	uint32_t drm_fb_h;
	bool drm_crtc_set;

	/* Hardware cursor state */
	bool cursor_visible;
	int32_t cursor_x;
	int32_t cursor_y;
	int32_t cursor_hot_x;
	int32_t cursor_hot_y;
	uint32_t cursor_w;
	uint32_t cursor_h;
	uint8_t cursor_pixels[VENUS_KMS_MAX_CURSOR_DIM * VENUS_KMS_MAX_CURSOR_DIM * 4U];
	uint32_t drm_cur_handle;
	uint32_t drm_cur_pitch;
	uint64_t drm_cur_size;
	uint8_t *drm_cur_ptr;

	/* Persistent GPU VRAM scanout target (zero-readback 2D + 3D composite) */
	VkImage scanout_img;
	VkDeviceMemory scanout_mem;
	uint32_t scanout_w;
	uint32_t scanout_h;
	bool scanout_initialized;
	bool vk_scanout_dirty;
};

struct kms_state {
	bool initialized;
	bool suspended;
	bool drm_active;
	bool drm_atomic_cap;
	int drm_fd;
	int uevent_fd;
	void *drm_lib;
	uint64_t hotplug_seq;
	uint32_t next_virtual_conn_id;

	/* libdrm function pointers */
	struct kms_drm_version *(*fn_get_ver)(int);
	void (*fn_free_ver)(struct kms_drm_version *);
	struct kms_drm_res *(*fn_get_res)(int);
	void (*fn_free_res)(struct kms_drm_res *);
	struct kms_drm_connector *(*fn_get_conn)(int, uint32_t);
	void (*fn_free_conn)(struct kms_drm_connector *);
	struct kms_drm_encoder *(*fn_get_enc)(int, uint32_t);
	void (*fn_free_enc)(struct kms_drm_encoder *);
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

	char backlight_path[300];
	uint32_t backlight_max;
	uint32_t saved_backlight;
	bool backlight_saved;

	/* On-Screen KDL live linear scanout aperture probe (read-only MMIO) */
	struct guestd_state *kdl_guest;
	uint32_t kdl_pci_vendor;
	uint32_t kdl_bar_index;
	uint64_t kdl_bar_size;
	int kdl_mmio_fd;
	const volatile uint32_t *kdl_disp_mmio;
	bool kdl_logged;
	struct venus_kdl_scanout_snapshot kdl_last_snap;
	int kdl_out0_pipe;
	uint32_t kdl_out0_w;
	uint32_t kdl_out0_h;
	uint32_t kdl_out0_stride;
	uint32_t kdl_out0_depth;

	struct kms_output outputs[VENUS_KMS_MAX_OUTPUTS];
	struct venus_rsp_kms_get_config cfg;

	/* Shared HOST_CACHED staging buffer for dirty-rect 2D upload / test readback */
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
kms_append_scaled_presets(struct venus_kms_output_info *o)
{
	if (o == NULL || o->mode_count == 0 || o->mode_count >= VENUS_KMS_MAX_MODES)
		return;
	uint32_t nat_w = o->modes[0].width;
	uint32_t nat_h = o->modes[0].height;
	uint32_t nat_ref = o->modes[0].refresh_mhz ? o->modes[0].refresh_mhz : 60000U;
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

static void
kms_populate_virtual_output_slot(struct kms_state *k, uint32_t idx,
	uint32_t conn_id, uint32_t pref_w, uint32_t pref_h,
	uint32_t pref_hz, uint32_t extra_flags)
{
	if (k == NULL || idx >= VENUS_KMS_MAX_OUTPUTS)
		return;
	if (pref_w < 64U || pref_w > 8192U)
		pref_w = 1920U;
	if (pref_h < 64U || pref_h > 8192U)
		pref_h = 1080U;
	if (pref_hz < 24000U || pref_hz > 360000U)
		pref_hz = 60000U;

	struct venus_kms_output_info *o = &k->cfg.outputs[idx];
	memset(o, 0, sizeof(*o));
	o->output_id = idx;
	o->connector_id = conn_id;
	o->flags = VENUS_KMS_OUT_CONNECTED | VENUS_KMS_OUT_ACTIVE
		| VENUS_KMS_OUT_VIRTUAL | VENUS_KMS_OUT_GAMMA_LUT | VENUS_KMS_OUT_CTM
		| VENUS_KMS_OUT_HDR_CAPABLE | VENUS_KMS_OUT_10BIT_SCANOUT
		| (extra_flags & VENUS_KMS_OUT_VRR_CAPABLE);
	o->dpms_state = VENUS_KMS_DPMS_ON;
	o->phys_width_mm = (pref_w >= 2560U) ? 597U : 527U;
	o->phys_height_mm = (pref_h >= 1440U) ? 336U : 296U;
	o->scale_percent = (pref_w >= 2560U && pref_h >= 1600U) ? 200U : 100U;
	snprintf(o->name, sizeof(o->name), "Virtual-%u", idx);

	o->mode_count = 1;
	o->modes[0].width = pref_w;
	o->modes[0].height = pref_h;
	o->modes[0].refresh_mhz = pref_hz;
	o->modes[0].h_sync_start = (uint16_t)(pref_w + 48U);
	o->modes[0].h_sync_end = (uint16_t)(pref_w + 80U);
	o->modes[0].h_total = (uint16_t)(pref_w + 160U);
	o->modes[0].v_sync_start = (uint16_t)(pref_h + 3U);
	o->modes[0].v_sync_end = (uint16_t)(pref_h + 8U);
	o->modes[0].v_total = (uint16_t)(pref_h + 30U);
	o->modes[0].pixel_clock_khz = (uint32_t)(
		((uint64_t)o->modes[0].h_total * (uint64_t)o->modes[0].v_total
		* (uint64_t)pref_hz + 500000ULL) / 1000000ULL);
	o->modes[0].flags = 1U;
	kms_append_scaled_presets(o);
	o->current_mode = o->modes[0];

	struct kms_output *ko = &k->outputs[idx];
	memset(ko, 0, sizeof(*ko));
	ko->active = true;
	ko->connected = true;
	ko->output_id = idx;
	ko->drm_connector_id = conn_id;
	ko->gamma_lut_size = VENUS_KMS_GAMMA_LUT_ENTRIES;
	ko->color_temp_k = 6500U;
	ko->gamma_x1000 = 1000U;
}

static void
kms_populate_default_virtual_output(struct kms_state *k)
{
	memset(&k->cfg, 0, sizeof(k->cfg));
	memset(k->outputs, 0, sizeof(k->outputs));
	k->cfg.output_count = 1;
	k->cfg.primary_output = 0;
	k->cfg.drm_active = 0;
	k->next_virtual_conn_id = 2U;
	snprintf(k->cfg.driver_name, sizeof(k->cfg.driver_name), "virtual-kms");
	kms_populate_virtual_output_slot(k, 0, 1U, 1920U, 1080U, 60000U, 0U);
}

/* Forward declarations for per-output lifecycle & event helpers */
static void kms_drain_drm_events_for(struct kms_state *k, int timeout_ms,
	struct kms_output *wait_out);
static inline void kms_drain_drm_events(struct kms_state *k, int timeout_ms);
static void kms_destroy_output_dmabuf(struct guestd_state *g,
	struct kms_state *k, struct kms_output *o);
static void kms_destroy_output_vk(struct guestd_state *g, struct kms_output *o);
static void kms_destroy_output_cursor(struct kms_state *k, struct kms_output *o);
static void kms_destroy_output_drm_fb(struct kms_state *k, struct kms_output *o);
static void kms_blank_output(struct kms_state *k, struct kms_output *o);
static void kms_update_drm_cursor(struct kms_state *k, struct kms_output *o,
	bool pixels_changed);

static void
kms_teardown_output(struct guestd_state *g, struct kms_state *k,
	struct kms_output *o, bool blank_hw)
{
	if (k == NULL || o == NULL)
		return;
	if (blank_hw && k->drm_active && o->drm_crtc_id != 0)
		kms_blank_output(k, o);
	if (k->drm_fd >= 0 && k->fn_destroy_prop_blob != NULL) {
		if (o->drm_gamma_blob_id != 0)
			(void)k->fn_destroy_prop_blob(k->drm_fd, o->drm_gamma_blob_id);
		if (o->drm_ctm_blob_id != 0)
			(void)k->fn_destroy_prop_blob(k->drm_fd, o->drm_ctm_blob_id);
		if (o->drm_hdr_blob_id != 0)
			(void)k->fn_destroy_prop_blob(k->drm_fd, o->drm_hdr_blob_id);
		if (o->drm_mode_blob_id != 0)
			(void)k->fn_destroy_prop_blob(k->drm_fd, o->drm_mode_blob_id);
	}
	kms_destroy_output_dmabuf(g, k, o);
	kms_destroy_output_vk(g, o);
	kms_destroy_output_cursor(k, o);
	kms_destroy_output_drm_fb(k, o);
	memset(o, 0, sizeof(*o));
}

/* Parse a NUL-separated Linux KOBJECT_UEVENT buffer for DRM hotplug events. */
static bool
kms_parse_drm_hotplug_uevent(const char *buf, size_t len)
{
	if (buf == NULL || len == 0)
		return false;
	bool is_drm = false;
	bool is_hotplug = false;
	size_t pos = 0;
	while (pos < len) {
		size_t tok_start = pos;
		while (pos < len && buf[pos] != '\0')
			pos++;
		size_t tok_len = pos - tok_start;
		if (tok_len == 13U && memcmp(buf + tok_start, "SUBSYSTEM=drm", 13U) == 0)
			is_drm = true;
		else if ((tok_len == 9U && memcmp(buf + tok_start, "HOTPLUG=1", 9U) == 0) ||
		    (tok_len == 13U && memcmp(buf + tok_start, "ACTION=change", 13U) == 0))
			is_hotplug = true;
		if (pos < len && buf[pos] == '\0')
			pos++;
	}
	return is_drm && is_hotplug;
}

static int
kms_open_uevent_socket(void)
{
#ifdef __linux__
	int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
		NETLINK_KOBJECT_UEVENT);
	if (fd < 0)
		return -1;
	struct sockaddr_nl sa;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_pid = (uint32_t)getpid();
	sa.nl_groups = 1U; /* Kernel uevents */
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
#else
	return -1;
#endif
}

static inline int
kms_uevent_fd(const struct kms_state *k)
{
	return (k != NULL) ? k->uevent_fd : -1;
}

static bool
kms_drain_uevents(struct kms_state *k)
{
#ifdef __linux__
	if (k == NULL || k->uevent_fd < 0)
		return false;
	bool saw_hotplug = false;
	char buf[4096];
	for (int iter = 0; iter < 32; iter++) {
		struct sockaddr_nl src;
		socklen_t slen = sizeof(src);
		memset(&src, 0, sizeof(src));
		ssize_t n = recvfrom(k->uevent_fd, buf, sizeof(buf), MSG_DONTWAIT,
			(struct sockaddr *)&src, &slen);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			break;
		}
		/* Reject spoofed userspace netlink messages; kernel uevents have nl_pid == 0 */
		if (slen < sizeof(src) || src.nl_family != AF_NETLINK || src.nl_pid != 0)
			continue;
		if (kms_parse_drm_hotplug_uevent(buf, (size_t)n))
			saw_hotplug = true;
	}
	return saw_hotplug;
#else
	(void)k;
	return false;
#endif
}

static void
kms_probe_output_atomic(struct kms_state *k, struct kms_output *o,
	struct venus_kms_output_info *oi, uint32_t *used_planes,
	uint32_t *used_plane_count)
{
	if (k == NULL || o == NULL || oi == NULL || !k->drm_atomic_cap ||
	    k->drm_fd < 0 || o->drm_connector_id == 0 || o->drm_crtc_id == 0)
		return;

	o->drm_atomic_ready = false;
	o->prop_conn_crtc_id = 0;
	o->prop_conn_hdr_metadata = 0;
	o->prop_conn_colorspace = 0;
	o->prop_crtc_active = 0;
	o->prop_crtc_mode_id = 0;
	o->prop_crtc_vrr_enabled = 0;
	o->prop_crtc_gamma_lut = 0;
	o->prop_crtc_ctm = 0;
	o->gamma_lut_size = 0;
	o->drm_primary_plane_id = 0;
	if (o->color_temp_k == 0)
		o->color_temp_k = 6500U;
	if (o->gamma_x1000 == 0)
		o->gamma_x1000 = 1000U;

	/* Connector properties */
	struct kms_drm_obj_props *op = k->fn_obj_get_props(
		k->drm_fd, o->drm_connector_id, KMS_DRM_MODE_OBJECT_CONNECTOR);
	if (op != NULL) {
		for (uint32_t pi = 0; pi < op->count_props; pi++) {
			struct kms_drm_prop *pr = k->fn_get_prop(k->drm_fd, op->props[pi]);
			if (pr != NULL) {
				if (strcmp(pr->name, "CRTC_ID") == 0)
					o->prop_conn_crtc_id = pr->prop_id;
				else if (strcmp(pr->name, "vrr_capable") == 0 && op->prop_values[pi] != 0)
					oi->flags |= VENUS_KMS_OUT_VRR_CAPABLE;
				else if (strcmp(pr->name, "HDR_OUTPUT_METADATA") == 0) {
					o->prop_conn_hdr_metadata = pr->prop_id;
					oi->flags |= VENUS_KMS_OUT_HDR_CAPABLE;
				} else if (strcmp(pr->name, "Colorspace") == 0) {
					o->prop_conn_colorspace = pr->prop_id;
				}
				k->fn_free_prop(pr);
			}
		}
		k->fn_free_obj_props(op);
	}

	/* CRTC properties */
	op = k->fn_obj_get_props(k->drm_fd, o->drm_crtc_id, KMS_DRM_MODE_OBJECT_CRTC);
	if (op != NULL) {
		for (uint32_t pi = 0; pi < op->count_props; pi++) {
			struct kms_drm_prop *pr = k->fn_get_prop(k->drm_fd, op->props[pi]);
			if (pr != NULL) {
				if (strcmp(pr->name, "ACTIVE") == 0)
					o->prop_crtc_active = pr->prop_id;
				else if (strcmp(pr->name, "MODE_ID") == 0)
					o->prop_crtc_mode_id = pr->prop_id;
				else if (strcmp(pr->name, "VRR_ENABLED") == 0)
					o->prop_crtc_vrr_enabled = pr->prop_id;
				else if (strcmp(pr->name, "GAMMA_LUT") == 0)
					o->prop_crtc_gamma_lut = pr->prop_id;
				else if (strcmp(pr->name, "GAMMA_LUT_SIZE") == 0 && op->prop_values[pi] > 0) {
					uint64_t gsz = op->prop_values[pi];
					o->gamma_lut_size = (gsz > 4096ULL) ? 4096U : (uint32_t)gsz;
				} else if (strcmp(pr->name, "CTM") == 0) {
					o->prop_crtc_ctm = pr->prop_id;
					oi->flags |= VENUS_KMS_OUT_CTM;
				}
				k->fn_free_prop(pr);
			}
		}
		k->fn_free_obj_props(op);
	}
	if (o->prop_crtc_gamma_lut != 0 && o->gamma_lut_size > 0)
		oi->flags |= VENUS_KMS_OUT_GAMMA_LUT;

	/* Find an unused primary plane compatible with o->drm_crtc_index */
	struct kms_drm_plane_res *pres = k->fn_get_plane_res(k->drm_fd);
	if (pres != NULL) {
		for (uint32_t pl = 0; pl < pres->count_planes && o->drm_primary_plane_id == 0; pl++) {
			uint32_t pid = pres->planes[pl];
			bool already_used = false;
			for (uint32_t up = 0; up < *used_plane_count; up++) {
				if (used_planes[up] == pid) {
					already_used = true;
					break;
				}
			}
			if (already_used)
				continue;

			struct kms_drm_plane *p = k->fn_get_plane(k->drm_fd, pid);
			if (p == NULL)
				continue;
			if (o->drm_crtc_index < 32U &&
			    (p->possible_crtcs & (1U << o->drm_crtc_index)) != 0) {
				struct kms_drm_obj_props *pp = k->fn_obj_get_props(
					k->drm_fd, p->plane_id, KMS_DRM_MODE_OBJECT_PLANE);
				if (pp != NULL) {
					bool is_primary = false;
					uint32_t p_fb = 0, p_crtc = 0;
					uint32_t p_sx = 0, p_sy = 0, p_sw = 0, p_sh = 0;
					uint32_t p_cx = 0, p_cy = 0, p_cw = 0, p_ch = 0;
					for (uint32_t pi = 0; pi < pp->count_props; pi++) {
						struct kms_drm_prop *pr = k->fn_get_prop(
							k->drm_fd, pp->props[pi]);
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
						o->drm_primary_plane_id = p->plane_id;
						o->prop_plane_fb_id = p_fb;
						o->prop_plane_crtc_id = p_crtc;
						o->prop_plane_src_x = p_sx;
						o->prop_plane_src_y = p_sy;
						o->prop_plane_src_w = p_sw;
						o->prop_plane_src_h = p_sh;
						o->prop_plane_crtc_x = p_cx;
						o->prop_plane_crtc_y = p_cy;
						o->prop_plane_crtc_w = p_cw;
						o->prop_plane_crtc_h = p_ch;
						if (p->formats != NULL) {
							for (uint32_t fi = 0; fi < p->count_formats && fi < 64U; fi++) {
								if (p->formats[fi] == KMS_DRM_FORMAT_XRGB2101010) {
									oi->flags |= VENUS_KMS_OUT_10BIT_SCANOUT;
									break;
								}
							}
						}
						if (*used_plane_count < VENUS_KMS_MAX_OUTPUTS)
							used_planes[(*used_plane_count)++] = p->plane_id;
					}
				}
			}
			k->fn_free_plane(p);
		}
		k->fn_free_plane_res(pres);
	}

	if (o->drm_primary_plane_id != 0 && o->prop_conn_crtc_id != 0 &&
	    o->prop_crtc_active != 0 && o->prop_crtc_mode_id != 0) {
		o->drm_atomic_ready = true;
		fprintf(stderr, "venus_guestd: KMS out[%u] color caps: gamma_lut=%u ctm=%u hdr=%u 10bit=%u\n",
			o->output_id, o->gamma_lut_size,
			(oi->flags & VENUS_KMS_OUT_CTM) ? 1U : 0U,
			(oi->flags & VENUS_KMS_OUT_HDR_CAPABLE) ? 1U : 0U,
			(oi->flags & VENUS_KMS_OUT_10BIT_SCANOUT) ? 1U : 0U);
	}
}

/*
 * Probe (or live re-probe after hotplug) all connected DRM connectors,
 * assigning distinct CRTCs and primary planes while preserving active scanout
 * resources for connectors that remained attached.
 */
static uint32_t
kms_probe_drm_outputs(struct guestd_state *g, struct kms_state *k, bool is_reprobe)
{
	if (k == NULL || k->drm_fd < 0 || k->fn_get_res == NULL ||
	    k->fn_free_res == NULL || k->fn_get_conn == NULL ||
	    k->fn_free_conn == NULL)
		return 0;

	struct kms_drm_res *res = k->fn_get_res(k->drm_fd);
	if (res == NULL || res->count_connectors <= 0) {
		if (res != NULL)
			k->fn_free_res(res);
		return 0;
	}

	struct kms_output new_outputs[VENUS_KMS_MAX_OUTPUTS];
	struct venus_kms_output_info new_cfg[VENUS_KMS_MAX_OUTPUTS];
	bool migrated[VENUS_KMS_MAX_OUTPUTS];
	memset(new_outputs, 0, sizeof(new_outputs));
	memset(new_cfg, 0, sizeof(new_cfg));
	memset(migrated, 0, sizeof(migrated));

	uint32_t used_crtc_mask = 0;
	uint32_t used_planes[VENUS_KMS_MAX_OUTPUTS];
	uint32_t used_plane_count = 0;

	/* Reserve CRTCs already owned by connectors that remain connected */
	if (is_reprobe) {
		for (int c = 0; c < res->count_connectors; c++) {
			struct kms_drm_connector *cn = k->fn_get_conn(k->drm_fd, res->connectors[c]);
			if (cn == NULL)
				continue;
			if (cn->connection == 1 && cn->count_modes > 0) {
				for (uint32_t oi = 0; oi < VENUS_KMS_MAX_OUTPUTS; oi++) {
					if (k->outputs[oi].active &&
					    k->outputs[oi].drm_connector_id == cn->connector_id &&
					    k->outputs[oi].drm_crtc_index < 32U) {
						used_crtc_mask |= (1U << k->outputs[oi].drm_crtc_index);
						if (k->outputs[oi].drm_primary_plane_id != 0 &&
						    used_plane_count < VENUS_KMS_MAX_OUTPUTS) {
							used_planes[used_plane_count++] =
								k->outputs[oi].drm_primary_plane_id;
						}
					}
				}
			}
			k->fn_free_conn(cn);
		}
	}

	uint32_t found = 0;
	for (int c = 0; c < res->count_connectors && found < VENUS_KMS_MAX_OUTPUTS; c++) {
		struct kms_drm_connector *cn = k->fn_get_conn(k->drm_fd, res->connectors[c]);
		if (cn == NULL)
			continue;
		if (cn->connection == 1 && cn->count_modes > 0) {
			struct kms_output *ko = &new_outputs[found];
			struct venus_kms_output_info *oi = &new_cfg[found];

			/* Check if this connector was already active before reprobe */
			int prev_idx = -1;
			if (is_reprobe) {
				for (uint32_t pi = 0; pi < VENUS_KMS_MAX_OUTPUTS; pi++) {
					if (k->outputs[pi].active && !migrated[pi] &&
					    k->outputs[pi].drm_connector_id == cn->connector_id) {
						prev_idx = (int)pi;
						migrated[pi] = true;
						*ko = k->outputs[pi];
						break;
					}
				}
			}

			ko->active = true;
			ko->connected = true;
			ko->output_id = found;
			ko->drm_connector_id = cn->connector_id;

			oi->output_id = found;
			oi->connector_id = cn->connector_id;
			oi->flags = VENUS_KMS_OUT_CONNECTED | VENUS_KMS_OUT_ACTIVE;
			oi->dpms_state = (prev_idx >= 0 && k->cfg.outputs[prev_idx].dpms_state != 0)
				? k->cfg.outputs[prev_idx].dpms_state : VENUS_KMS_DPMS_ON;
			oi->phys_width_mm = cn->mmWidth;
			oi->phys_height_mm = cn->mmHeight;
			oi->scale_percent = (cn->modes[0].hdisplay >= 2560 &&
				cn->mmWidth > 0 && cn->mmWidth < 400) ? 200U : 100U;
			snprintf(oi->name, sizeof(oi->name), "%s-%u",
				kms_connector_type_name(cn->connector_type),
				cn->connector_type_id);

			uint32_t mc = (uint32_t)cn->count_modes;
			if (mc > VENUS_KMS_MAX_MODES)
				mc = VENUS_KMS_MAX_MODES;
			oi->mode_count = mc;
			for (uint32_t m = 0; m < mc; m++) {
				oi->modes[m].width = cn->modes[m].hdisplay;
				oi->modes[m].height = cn->modes[m].vdisplay;
				oi->modes[m].refresh_mhz = cn->modes[m].vrefresh * 1000U;
				oi->modes[m].pixel_clock_khz = cn->modes[m].clock;
				oi->modes[m].h_sync_start = cn->modes[m].hsync_start;
				oi->modes[m].h_sync_end = cn->modes[m].hsync_end;
				oi->modes[m].h_total = cn->modes[m].htotal;
				oi->modes[m].v_sync_start = cn->modes[m].vsync_start;
				oi->modes[m].v_sync_end = cn->modes[m].vsync_end;
				oi->modes[m].v_total = cn->modes[m].vtotal;
				oi->modes[m].flags = (cn->modes[m].type & 0x08U) ? 1U : 0U;
			}
			kms_append_scaled_presets(oi);

			ko->drm_mode_count = mc;
			memcpy(ko->drm_modes, cn->modes,
				mc * sizeof(struct kms_drm_mode_info));

			if (prev_idx >= 0) {
				/*
				 * Check whether the previously active physical mode still exists
				 * on this connector (handles cable swap to a different monitor
				 * on the same HDMI/DP port without leaving an invalid timing).
				 */
				bool cur_still_valid = false;
				for (uint32_t m = 0; m < mc; m++) {
					if (ko->drm_modes[m].hdisplay == ko->drm_cur_mode.hdisplay &&
					    ko->drm_modes[m].vdisplay == ko->drm_cur_mode.vdisplay &&
					    ko->drm_modes[m].vrefresh == ko->drm_cur_mode.vrefresh &&
					    ko->drm_modes[m].clock == ko->drm_cur_mode.clock) {
						cur_still_valid = true;
						break;
					}
				}
				if (cur_still_valid) {
					oi->current_mode = k->cfg.outputs[prev_idx].current_mode;
					if (oi->current_mode.width == 0 || oi->current_mode.height == 0)
						oi->current_mode = oi->modes[0];
				} else {
					oi->current_mode = oi->modes[0];
					ko->drm_cur_mode = ko->drm_modes[0];
					ko->drm_atomic_modeset_done = false;
					ko->drm_crtc_set = false;
					ko->scanout_initialized = false;
					ko->vk_scanout_dirty = true;
					for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++) {
						ko->dmabuf_slots[si].border_dirty = true;
						kms_slot_mark_full(&ko->dmabuf_slots[si]);
					}
				}
				if ((k->cfg.outputs[prev_idx].flags & VENUS_KMS_OUT_VRR_CAPABLE) != 0)
					oi->flags |= VENUS_KMS_OUT_VRR_CAPABLE;
				if ((k->cfg.outputs[prev_idx].flags & VENUS_KMS_OUT_VRR_ENABLED) != 0)
					oi->flags |= VENUS_KMS_OUT_VRR_ENABLED;
			}
			if (prev_idx < 0 || ko->drm_crtc_id == 0) {
				if (prev_idx < 0) {
					oi->current_mode = oi->modes[0];
					ko->drm_cur_mode = ko->drm_modes[0];
				}

				/* Pick an unused CRTC compatible with this connector's encoder */
				uint32_t picked_crtc = 0;
				uint32_t picked_idx = 0;
				uint32_t possible_mask = 0;

				if (cn->encoder_id != 0 && k->fn_get_enc != NULL &&
				    k->fn_free_enc != NULL) {
					struct kms_drm_encoder *enc = k->fn_get_enc(
						k->drm_fd, cn->encoder_id);
					if (enc != NULL) {
						possible_mask = enc->possible_crtcs;
						if (enc->crtc_id != 0) {
							for (int ci = 0; ci < res->count_crtcs && ci < 32; ci++) {
								if (res->crtcs[ci] == enc->crtc_id &&
								    (used_crtc_mask & (1U << ci)) == 0) {
									picked_crtc = enc->crtc_id;
									picked_idx = (uint32_t)ci;
									break;
								}
							}
						}
						k->fn_free_enc(enc);
					}
				}
				/* Fallback: inspect all connector encoders for possible_crtcs */
				if (picked_crtc == 0 && k->fn_get_enc != NULL &&
				    k->fn_free_enc != NULL) {
					for (int ei = 0; ei < cn->count_encoders && picked_crtc == 0; ei++) {
						struct kms_drm_encoder *enc = k->fn_get_enc(
							k->drm_fd, cn->encoders[ei]);
						if (enc == NULL)
							continue;
						possible_mask |= enc->possible_crtcs;
						for (int ci = 0; ci < res->count_crtcs && ci < 32; ci++) {
							if ((enc->possible_crtcs & (1U << ci)) != 0 &&
							    (used_crtc_mask & (1U << ci)) == 0) {
								picked_crtc = res->crtcs[ci];
								picked_idx = (uint32_t)ci;
								break;
							}
						}
						k->fn_free_enc(enc);
					}
				}
				if (picked_crtc == 0) {
					for (int ci = 0; ci < res->count_crtcs && ci < 32; ci++) {
						if ((used_crtc_mask & (1U << ci)) == 0 &&
						    (possible_mask == 0 || (possible_mask & (1U << ci)) != 0)) {
							picked_crtc = res->crtcs[ci];
							picked_idx = (uint32_t)ci;
							break;
						}
					}
				}
				if (picked_crtc != 0) {
					ko->drm_crtc_id = picked_crtc;
					ko->drm_crtc_index = picked_idx;
					used_crtc_mask |= (1U << picked_idx);
					kms_probe_output_atomic(k, ko, oi,
						used_planes, &used_plane_count);
				}
			}

			fprintf(stderr, "venus_guestd: KMS output[%u]='%s' %ux%u (conn=%u crtc=%u plane=%u atomic=%d%s)\n",
				found, oi->name, oi->current_mode.width, oi->current_mode.height,
				ko->drm_connector_id, ko->drm_crtc_id, ko->drm_primary_plane_id,
				ko->drm_atomic_ready ? 1 : 0,
				(prev_idx >= 0) ? " preserved" : " new");
			found++;
		}
		k->fn_free_conn(cn);
	}

	/* Tear down any previously connected outputs that disappeared */
	if (is_reprobe) {
		for (uint32_t pi = 0; pi < VENUS_KMS_MAX_OUTPUTS; pi++) {
			if (k->outputs[pi].active && !migrated[pi]) {
				fprintf(stderr, "venus_guestd: KMS output disconnected (conn=%u crtc=%u)\n",
					k->outputs[pi].drm_connector_id, k->outputs[pi].drm_crtc_id);
				kms_teardown_output(g, k, &k->outputs[pi], true);
			}
		}
	}

	/* Commit new output table (res freed cleanly AFTER all crtc lookups!) */
	memcpy(k->outputs, new_outputs, sizeof(k->outputs));
	memcpy(k->cfg.outputs, new_cfg, sizeof(k->cfg.outputs));
	k->cfg.output_count = found;
	if (k->cfg.primary_output >= found)
		k->cfg.primary_output = 0;

	k->fn_free_res(res);
	return found;
}

static void
kms_init_kdl_aperture(struct kms_state *k, int card_idx)
{
	if (k == NULL || card_idx < 0 || card_idx >= 16)
		return;

	char link_path[128];
	char target[256];
	snprintf(link_path, sizeof(link_path), "/sys/class/drm/card%d/device",
		card_idx);
	ssize_t n = readlink(link_path, target, sizeof(target) - 1);
	if (n <= 0)
		return;
	target[n] = '\0';

	const char *bdf = strrchr(target, '/');
	bdf = (bdf != NULL) ? (bdf + 1) : target;
	if (!is_valid_pci_bdf(bdf))
		return;

	char path[320];
	uint32_t vid = 0;
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/vendor", bdf);
	if (!read_hex_file(path, &vid) || vid == RENKU_VENUS_PCI_VENDOR_ID)
		return;

	uint64_t bar_size[6] = { 0 };
	uint64_t bar_flags[6] = { 0 };
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource", bdf);
	FILE *rf = fopen(path, "r");
	if (rf == NULL)
		return;
	for (int b = 0; b < 6; b++) {
		unsigned long long start = 0, end = 0, flags = 0;
		if (fscanf(rf, "%llx %llx %llx", &start, &end, &flags) != 3)
			break;
		if (end > start) {
			bar_size[b] = (uint64_t)(end - start + 1ULL);
			bar_flags[b] = (uint64_t)flags;
		}
	}
	fclose(rf);

	/* Linux IORESOURCE_MEM = 0x200, IORESOURCE_PREFETCH = 0x2000 */
	k->kdl_pci_vendor = vid;
	if (vid == 0x8086U && bar_size[0] >= 0x80000ULL
	    && (bar_flags[0] & 0x200ULL) != 0ULL
	    && bar_size[2] > 0
	    && (bar_flags[2] & (0x200ULL | 0x2000ULL)) == (0x200ULL | 0x2000ULL)) {
		snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", bdf);
		int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		if (fd < 0)
			return;
		void *m = mmap(NULL, 0x4000, PROT_READ, MAP_SHARED, fd, 0x70000);
		if (m == MAP_FAILED) {
			close(fd);
			return;
		}
		k->kdl_mmio_fd = fd;
		k->kdl_disp_mmio = (const volatile uint32_t *)m;
		k->kdl_bar_index = 2U;
		k->kdl_bar_size = bar_size[2];
		fprintf(stderr,
			"venus_guestd: KDL scanout probe ready on Intel %s (BAR2=%llu MiB)\n",
			bdf, (unsigned long long)(bar_size[2] >> 20));
	}
}


static void
kms_publish_kdl_scanout(struct guestd_state *g, struct kms_state *k,
	int preferred_pipe, uint32_t w, uint32_t h, uint32_t stride, uint32_t depth)
{
	if (g == NULL || g->ch0_hdr == NULL || k == NULL)
		return;

	k->kdl_out0_pipe = preferred_pipe;
	k->kdl_out0_w = w;
	k->kdl_out0_h = h;
	k->kdl_out0_stride = stride;
	k->kdl_out0_depth = depth;

	struct venus_kdl_scanout_snapshot snap;
	memset(&snap, 0, sizeof(snap));

	uint64_t bar_off = 0;
	if (w > 0 && h > 0 && stride > 0 && k->kdl_disp_mmio != NULL
	    && venus_kdl_igd_probe_linear_plane_pipe(k->kdl_disp_mmio,
			preferred_pipe, stride, h, k->kdl_bar_size, &bar_off)) {
		snap.valid = 1U;
		snap.bar_index = k->kdl_bar_index;
		snap.width = w;
		snap.height = h;
		snap.stride = stride;
		snap.depth = depth;
		snap.bar_offset = bar_off;
	}

	if (memcmp(&snap, &k->kdl_last_snap, sizeof(snap)) != 0) {
		venus_kdl_scanout_publish(&g->ch0_hdr->kdl_scanout, &snap);
		k->kdl_last_snap = snap;
		/* Ring BAR0 G2H doorbell unconditionally so host KDL sync wakes promptly. */
		if (g->bar0 != NULL) {
			pthread_mutex_lock(&g->bar0_lock);
			g->bar0[VENUS_REG_DOORBELL_G2H / 4U] = 1U;
			pthread_mutex_unlock(&g->bar0_lock);
		}
		if (snap.valid != 0 && !k->kdl_logged) {
			k->kdl_logged = true;
			fprintf(stderr,
				"venus_guestd: KDL linear scanout exported BAR%u+0x%llx %ux%u %ubpp stride=%u\n",
				snap.bar_index, (unsigned long long)snap.bar_offset,
				snap.width, snap.height, snap.depth, snap.stride);
		}
	}
}


static void
guestd_kms_init(struct guestd_state *g)
{
	if (g->kms != NULL)
		return;
	struct kms_state *k = (struct kms_state *)calloc(1, sizeof(*k));
	if (k == NULL)
		return;
	k->kdl_guest = g;
	k->kdl_out0_pipe = -1;
	k->drm_fd = -1;
	k->uevent_fd = -1;
	k->kdl_mmio_fd = -1;
	k->initialized = true;
	kms_populate_default_virtual_output(k);
	k->cfg.vram_composite_active = g->vk_ready ? 1U : 0U;

	/* Probe real Linux DRM/KMS via dlopen("libdrm.so.2") when available */
	void *lib = dlopen("libdrm.so.2", RTLD_LAZY | RTLD_LOCAL);
	if (lib != NULL) {
		*(void **)&k->fn_get_ver = dlsym(lib, "drmGetVersion");
		*(void **)&k->fn_free_ver = dlsym(lib, "drmFreeVersion");
		*(void **)&k->fn_get_res = dlsym(lib, "drmModeGetResources");
		*(void **)&k->fn_free_res = dlsym(lib, "drmModeFreeResources");
		*(void **)&k->fn_get_conn = dlsym(lib, "drmModeGetConnector");
		*(void **)&k->fn_free_conn = dlsym(lib, "drmModeFreeConnector");
		*(void **)&k->fn_get_enc = dlsym(lib, "drmModeGetEncoder");
		*(void **)&k->fn_free_enc = dlsym(lib, "drmModeFreeEncoder");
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

		if (k->fn_get_res != NULL && k->fn_free_res != NULL &&
		    k->fn_get_conn != NULL && k->fn_free_conn != NULL) {
			for (int card = 0; card < 4; card++) {
				char devpath[32];
				snprintf(devpath, sizeof(devpath), "/dev/dri/card%d", card);
				int fd = open(devpath, O_RDWR | O_CLOEXEC | O_NONBLOCK);
				if (fd < 0)
					continue;
				k->drm_fd = fd;
				k->drm_atomic_cap = false;
				if (k->fn_set_client_cap != NULL &&
				    k->fn_get_plane_res != NULL && k->fn_free_plane_res != NULL &&
				    k->fn_get_plane != NULL && k->fn_free_plane != NULL &&
				    k->fn_obj_get_props != NULL && k->fn_free_obj_props != NULL &&
				    k->fn_get_prop != NULL && k->fn_free_prop != NULL &&
				    k->fn_create_prop_blob != NULL && k->fn_destroy_prop_blob != NULL &&
				    k->fn_atomic_alloc != NULL && k->fn_atomic_free != NULL &&
				    k->fn_atomic_add_prop != NULL && k->fn_atomic_commit != NULL) {
					(void)k->fn_set_client_cap(fd, KMS_DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1ULL);
					if (k->fn_set_client_cap(fd, KMS_DRM_CLIENT_CAP_ATOMIC, 1ULL) == 0)
						k->drm_atomic_cap = true;
				}
				uint32_t found = kms_probe_drm_outputs(g, k, false);
				if (found > 0) {
					k->drm_lib = lib;
					k->drm_active = true;
					k->cfg.drm_active = 1;
					if (k->fn_get_ver != NULL && k->fn_free_ver != NULL) {
						struct kms_drm_version *ver = k->fn_get_ver(fd);
						if (ver != NULL) {
							if (ver->name != NULL && ver->name_len > 0)
								snprintf(k->cfg.driver_name, sizeof(k->cfg.driver_name),
									"%.*s", ver->name_len, ver->name);
							k->fn_free_ver(ver);
						}
					}
					k->uevent_fd = kms_open_uevent_socket();
					kms_init_kdl_aperture(k, card);
					fprintf(stderr, "venus_guestd: KMS ready on '%s' (%u output(s), atomic=%d, uevent_fd=%d)\n",
						k->cfg.driver_name, found,
						k->drm_atomic_cap ? 1 : 0, k->uevent_fd);
					break;
				}
				k->drm_fd = -1;
				k->drm_atomic_cap = false;
				close(fd);
			}
		}
		if (!k->drm_active) {
			kms_populate_default_virtual_output(k);
			dlclose(lib);
		}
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

static inline bool
kms_output_flip_pending(struct kms_state *k, struct kms_output *o)
{
	if (k == NULL || o == NULL || !o->drm_flip_pending)
		return false;
	if (o->drm_flip_submit_ns != 0) {
		uint64_t now = monotonic_ns();
		if (now >= o->drm_flip_submit_ns &&
		    now - o->drm_flip_submit_ns >= 50ULL * 1000000ULL) {
			kms_drain_drm_events_for(k, 0, o);
			o->drm_flip_pending = false;
			return false;
		}
	}
	return true;
}

static inline bool
kms_drm_flip_pending(struct kms_state *k)
{
	if (k == NULL)
		return false;
	for (uint32_t i = 0; i < VENUS_KMS_MAX_OUTPUTS; i++) {
		if (k->outputs[i].active && kms_output_flip_pending(k, &k->outputs[i]))
			return true;
	}
	return false;
}

static inline int
kms_drm_event_fd(const struct kms_state *k)
{
	return (k != NULL) ? k->drm_fd : -1;
}

static void
kms_drain_drm_events_for(struct kms_state *k, int timeout_ms,
	struct kms_output *wait_out)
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
				if (wait_out != NULL)
					wait_out->drm_flip_pending = false;
				else {
					for (uint32_t i = 0; i < VENUS_KMS_MAX_OUTPUTS; i++)
						k->outputs[i].drm_flip_pending = false;
				}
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
			if (timeout_ms > 0 && wait_out != NULL)
				wait_out->drm_flip_pending = false;
			return;
		}
		if (prc == 0 || (pfd.revents & POLLIN) == 0) {
			if (timeout_ms > 0 && wait_out != NULL)
				wait_out->drm_flip_pending = false;
			return;
		}
		bool got_target = false;
		for (;;) {
			uint8_t evbuf[1024];
			ssize_t n = read(k->drm_fd, evbuf, sizeof(evbuf));
			if (n < 0) {
				if (errno == EINTR)
					continue;
				break;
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
					uint64_t vb_ns = (uint64_t)vb.tv_sec * 1000000000ULL
						+ (uint64_t)vb.tv_usec * 1000ULL;
					bool matched = false;
					for (uint32_t i = 0; i < VENUS_KMS_MAX_OUTPUTS; i++) {
						struct kms_output *co = &k->outputs[i];
						if (!co->active)
							continue;
						if (vb.crtc_id == 0 || co->drm_crtc_id == vb.crtc_id) {
							co->drm_flip_pending = false;
							co->vblank_seq = vb.sequence;
							co->last_vblank_ns = vb_ns;
							if (i == 0 && k->kdl_guest != NULL && k->kdl_out0_w > 0) {
								kms_publish_kdl_scanout(k->kdl_guest, k,
									k->kdl_out0_pipe, k->kdl_out0_w,
									k->kdl_out0_h, k->kdl_out0_stride,
									k->kdl_out0_depth);
							}
							matched = true;
							if (wait_out == NULL || wait_out == co)
								got_target = true;
						}
					}
					if (!matched && wait_out != NULL) {
						wait_out->drm_flip_pending = false;
						got_target = true;
					}
				}
				pos += ev.length;
			}
		}
		if (got_target || timeout_ms <= 0)
			return;
		if (wait_out != NULL && !wait_out->drm_flip_pending)
			return;
		if (wait_out == NULL && !kms_drm_flip_pending(k))
			return;
	}
}

static inline void
kms_drain_drm_events(struct kms_state *k, int timeout_ms)
{
	kms_drain_drm_events_for(k, timeout_ms, NULL);
}

static void
kms_blank_output(struct kms_state *k, struct kms_output *o)
{
	if (k == NULL || o == NULL || !k->drm_active || k->drm_fd < 0 ||
	    o->drm_crtc_id == 0)
		return;
	if (o == &k->outputs[0] && k->kdl_guest != NULL)
		kms_publish_kdl_scanout(k->kdl_guest, k, -1, 0, 0, 0, 0);
	if (o->drm_flip_pending)
		kms_drain_drm_events_for(k, 25, o);
	if (k->fn_set_cursor != NULL)
		(void)k->fn_set_cursor(k->drm_fd, o->drm_crtc_id, 0, 0, 0);
	if (o->drm_atomic_ready && k->fn_atomic_alloc != NULL &&
	    k->fn_atomic_add_prop != NULL && k->fn_atomic_commit != NULL &&
	    k->fn_atomic_free != NULL) {
		void *req = k->fn_atomic_alloc();
		if (req != NULL) {
			(void)k->fn_atomic_add_prop(req, o->drm_primary_plane_id,
				o->prop_plane_fb_id, 0);
			(void)k->fn_atomic_add_prop(req, o->drm_primary_plane_id,
				o->prop_plane_crtc_id, 0);
			(void)k->fn_atomic_add_prop(req, o->drm_connector_id,
				o->prop_conn_crtc_id, 0);
			(void)k->fn_atomic_add_prop(req, o->drm_crtc_id,
				o->prop_crtc_mode_id, 0);
			(void)k->fn_atomic_add_prop(req, o->drm_crtc_id,
				o->prop_crtc_active, 0);
			(void)k->fn_atomic_commit(k->drm_fd, req,
				KMS_DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
			k->fn_atomic_free(req);
			if (o->drm_mode_blob_id != 0 && k->fn_destroy_prop_blob != NULL) {
				(void)k->fn_destroy_prop_blob(k->drm_fd, o->drm_mode_blob_id);
				o->drm_mode_blob_id = 0;
			}
			o->drm_atomic_modeset_done = false;
			o->drm_crtc_set = false;
			return;
		}
	}
	if (k->fn_set_crtc != NULL) {
		(void)k->fn_set_crtc(k->drm_fd, o->drm_crtc_id, 0, 0, 0,
			NULL, 0, NULL);
		o->drm_crtc_set = false;
	}
}

static void
kms_write_backlight_raw(struct kms_state *k, uint32_t level)
{
	if (k == NULL || k->backlight_path[0] == '\0' || k->backlight_max == 0)
		return;
	if (level > k->backlight_max)
		level = k->backlight_max;
	int bfd = open(k->backlight_path, O_WRONLY | O_CLOEXEC);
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

static bool
kms_read_backlight_raw(const struct kms_state *k, uint32_t *out_level)
{
	if (k == NULL || out_level == NULL || k->backlight_path[0] == '\0')
		return false;
	FILE *bf = fopen(k->backlight_path, "r");
	if (bf == NULL)
		return false;
	unsigned int val = 0;
	bool ok = (fscanf(bf, "%u", &val) == 1);
	fclose(bf);
	if (ok)
		*out_level = (uint32_t)val;
	return ok;
}

static void
kms_save_and_blank_backlight(struct kms_state *k)
{
	if (k == NULL || k->backlight_path[0] == '\0' || k->backlight_max == 0)
		return;
	if (!k->backlight_saved) {
		uint32_t cur = k->backlight_max;
		if (kms_read_backlight_raw(k, &cur))
			k->saved_backlight = cur;
		else
			k->saved_backlight = k->backlight_max;
		k->backlight_saved = true;
	}
	kms_write_backlight_raw(k, 0);
}

static void
kms_restore_backlight(struct kms_state *k)
{
	if (k == NULL || !k->backlight_saved)
		return;
	kms_write_backlight_raw(k, k->saved_backlight);
	k->backlight_saved = false;
}

static void
kms_mark_output_for_modeset(struct kms_output *o)
{
	if (o == NULL || !o->active)
		return;
	o->scanout_initialized = false;
	o->vk_scanout_dirty = true;
	o->drm_atomic_modeset_done = false;
	o->drm_crtc_set = false;
	for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++) {
		o->dmabuf_slots[si].border_dirty = true;
		kms_slot_mark_full(&o->dmabuf_slots[si]);
	}
}

static void
kms_blank_for_shutdown(struct kms_state *k)
{
	if (k == NULL)
		return;
	if (k->kdl_guest != NULL)
		kms_publish_kdl_scanout(k->kdl_guest, k, -1, 0, 0, 0, 0);
	/* Turn off panel backlight first so display goes cleanly black */
	kms_write_backlight_raw(k, 0);
	/* Disable hardware cursor and CRTC scanout on ALL active outputs */
	for (uint32_t i = 0; i < VENUS_KMS_MAX_OUTPUTS; i++) {
		if (k->outputs[i].active)
			kms_blank_output(k, &k->outputs[i]);
	}
}

static void
kms_destroy_output_dmabuf(struct guestd_state *g, struct kms_state *k,
	struct kms_output *o)
{
	if (k == NULL || o == NULL)
		return;
	if (o == &k->outputs[0] && g != NULL)
		kms_publish_kdl_scanout(g, k, -1, 0, 0, 0, 0);
	if (o->drm_flip_pending)
		kms_drain_drm_events_for(k, 25, o);
	if (g != NULL && g->vk_ready && g->vk.DeviceWaitIdle != NULL)
		g->vk.DeviceWaitIdle(g->vk_device);
	for (uint32_t i = 0; i < KMS_DMABUF_SLOTS; i++) {
		struct kms_dmabuf_slot *s = &o->dmabuf_slots[i];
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
	if (o->drm_mode_blob_id != 0 && k->drm_fd >= 0 &&
	    k->fn_destroy_prop_blob != NULL) {
		(void)k->fn_destroy_prop_blob(k->drm_fd, o->drm_mode_blob_id);
		o->drm_mode_blob_id = 0;
	}
	o->dmabuf_active = false;
	o->dmabuf_w = 0;
	o->dmabuf_h = 0;
	o->dmabuf_next = 0;
	o->drm_atomic_modeset_done = false;
}

static bool
kms_ensure_dmabuf_scanout(struct guestd_state *g, struct kms_state *k,
	struct kms_output *o)
{
	if (g == NULL || k == NULL || o == NULL || !k->drm_active || k->drm_fd < 0 ||
	    o->drm_crtc_id == 0 || o->drm_connector_id == 0 ||
	    !g->vk_ready || !g->vk_has_dmabuf_export || o->dmabuf_failed ||
	    k->fn_add_fb2 == NULL || k->fn_prime_fd_to_handle == NULL ||
	    g->vk.GetMemoryFdKHR == NULL || g->vk.GetImageSubresourceLayout == NULL)
		return false;

	uint32_t w = o->drm_cur_mode.hdisplay;
	uint32_t h = o->drm_cur_mode.vdisplay;
	if (w == 0 || h == 0 || w > 8192U || h > 8192U)
		return false;

	bool use_10bit = (o->want_10bit && o->output_id < VENUS_KMS_MAX_OUTPUTS &&
		(k->cfg.outputs[o->output_id].flags & VENUS_KMS_OUT_10BIT_SCANOUT) != 0);

	if (o->dmabuf_active && o->dmabuf_w == w && o->dmabuf_h == h &&
	    o->dmabuf_10bit == use_10bit)
		return true;

retry_format:
	kms_destroy_output_dmabuf(g, k, o);

	struct vk_funcs *vk = &g->vk;
	uint32_t drm_fmt = use_10bit ? KMS_DRM_FORMAT_XRGB2101010 : KMS_DRM_FORMAT_XRGB8888;
	for (uint32_t i = 0; i < KMS_DMABUF_SLOTS; i++) {
		struct kms_dmabuf_slot *s = &o->dmabuf_slots[i];
		struct VkExternalMemoryImageCreateInfo emi;
		memset(&emi, 0, sizeof(emi));
		emi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
		emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

		struct VkImageCreateInfo ici;
		memset(&ici, 0, sizeof(ici));
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.pNext = &emi;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = use_10bit ? KMS_VK_FORMAT_A2R10G10B10_UNORM_PACK32
			: VK_FORMAT_B8G8R8A8_UNORM;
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
			fprintf(stderr, "venus_guestd: DMA-BUF CreateImage(%ux%u) failed on out[%u]\n",
				w, h, o->output_id);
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
		    dmabuf_fd < 0)
			goto fail;

		int prc = k->fn_prime_fd_to_handle(k->drm_fd, dmabuf_fd, &s->gem_handle);
		close(dmabuf_fd);
		if (prc != 0 || s->gem_handle == 0)
			goto fail;

		uint32_t handles[4] = { s->gem_handle, 0, 0, 0 };
		uint32_t pitches[4] = { s->pitch, 0, 0, 0 };
		uint32_t offsets[4] = { s->offset, 0, 0, 0 };
		if (k->fn_add_fb2(k->drm_fd, w, h, drm_fmt,
		    handles, pitches, offsets, &s->fb_id, 0) != 0 || s->fb_id == 0)
			goto fail;

		s->initialized = false;
		s->border_dirty = true;
		kms_slot_mark_full(s);
	}

	o->dmabuf_w = w;
	o->dmabuf_h = h;
	o->dmabuf_next = 0;
	o->dmabuf_10bit = use_10bit;
	o->dmabuf_active = true;
	fprintf(stderr, "venus_guestd: zero-readback DMA-BUF scanout ready out[%u] %ux%u %s (fb=%u,%u)\n",
		o->output_id, w, h, use_10bit ? "XRGB2101010" : "XRGB8888",
		o->dmabuf_slots[0].fb_id, o->dmabuf_slots[1].fb_id);
	return true;

fail:
	kms_destroy_output_dmabuf(g, k, o);
	if (use_10bit) {
		fprintf(stderr, "venus_guestd: 10-bit XRGB2101010 DMA-BUF failed on out[%u]; falling back to 8-bit XRGB8888\n",
			o->output_id);
		o->want_10bit = false;
		use_10bit = false;
		goto retry_format;
	}
	o->dmabuf_failed = true;
	return false;
}

static bool
kms_drm_flip_fb(struct kms_state *k, struct kms_output *o, uint32_t fb_id,
	bool want_vsync)
{
	if (k == NULL || o == NULL || !k->drm_active || k->drm_fd < 0 ||
	    fb_id == 0 || o->drm_crtc_id == 0 || o->drm_connector_id == 0)
		return false;

	if (o->drm_flip_pending)
		kms_drain_drm_events_for(k, 50, o);

	if (o->drm_atomic_ready && k->fn_atomic_alloc != NULL &&
	    k->fn_atomic_add_prop != NULL && k->fn_atomic_commit != NULL &&
	    k->fn_atomic_free != NULL) {
		if (!o->drm_atomic_modeset_done) {
			if (o->drm_mode_blob_id != 0 && k->fn_destroy_prop_blob != NULL) {
				(void)k->fn_destroy_prop_blob(k->drm_fd, o->drm_mode_blob_id);
				o->drm_mode_blob_id = 0;
			}
			if (k->fn_create_prop_blob(k->drm_fd, &o->drm_cur_mode,
			    sizeof(o->drm_cur_mode), &o->drm_mode_blob_id) != 0)
				goto legacy_flip;
		}

		void *areq = k->fn_atomic_alloc();
		if (areq == NULL)
			goto legacy_flip;

		uint32_t w = o->dmabuf_w ? o->dmabuf_w : o->drm_cur_mode.hdisplay;
		uint32_t h = o->dmabuf_h ? o->dmabuf_h : o->drm_cur_mode.vdisplay;
		uint32_t flags = 0;
		int add_err = 0;
		if (!o->drm_atomic_modeset_done) {
			flags = KMS_DRM_MODE_ATOMIC_ALLOW_MODESET;
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_connector_id,
				o->prop_conn_crtc_id, o->drm_crtc_id) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_crtc_id,
				o->prop_crtc_mode_id, o->drm_mode_blob_id) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_crtc_id,
				o->prop_crtc_active, 1ULL) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_crtc_id, o->drm_crtc_id) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_src_x, 0) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_src_y, 0) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_src_w, ((uint64_t)w) << 16) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_src_h, ((uint64_t)h) << 16) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_crtc_x, 0) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_crtc_y, 0) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_crtc_w, w) < 0);
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
				o->prop_plane_crtc_h, h) < 0);
			if (o->prop_crtc_gamma_lut != 0) {
				add_err |= (k->fn_atomic_add_prop(areq, o->drm_crtc_id,
					o->prop_crtc_gamma_lut, o->drm_gamma_blob_id) < 0);
			}
			if (o->prop_crtc_ctm != 0) {
				add_err |= (k->fn_atomic_add_prop(areq, o->drm_crtc_id,
					o->prop_crtc_ctm, o->drm_ctm_blob_id) < 0);
			}
			if (o->prop_conn_hdr_metadata != 0) {
				add_err |= (k->fn_atomic_add_prop(areq, o->drm_connector_id,
					o->prop_conn_hdr_metadata, o->drm_hdr_blob_id) < 0);
			}
		} else {
			flags = KMS_DRM_MODE_ATOMIC_NONBLOCK | KMS_DRM_MODE_PAGE_FLIP_EVENT;
		}
		if (o->prop_crtc_vrr_enabled != 0 && o->output_id < VENUS_KMS_MAX_OUTPUTS) {
			uint64_t vrr = (k->cfg.outputs[o->output_id].flags & VENUS_KMS_OUT_VRR_ENABLED)
				? 1ULL : 0ULL;
			add_err |= (k->fn_atomic_add_prop(areq, o->drm_crtc_id,
				o->prop_crtc_vrr_enabled, vrr) < 0);
		}
		add_err |= (k->fn_atomic_add_prop(areq, o->drm_primary_plane_id,
			o->prop_plane_fb_id, fb_id) < 0);
		if (add_err != 0) {
			k->fn_atomic_free(areq);
			goto legacy_flip;
		}

		errno = 0;
		int rc = k->fn_atomic_commit(k->drm_fd, areq, flags, NULL);
		int saved_errno = errno;
		k->fn_atomic_free(areq);
		if (rc == 0) {
			bool was_initial = !o->drm_atomic_modeset_done;
			o->drm_atomic_modeset_done = true;
			o->drm_crtc_set = true;
			if ((flags & KMS_DRM_MODE_PAGE_FLIP_EVENT) != 0) {
				o->drm_flip_pending = true;
				o->drm_flip_submit_ns = monotonic_ns();
				(void)want_vsync;
			}
			if (was_initial && o->cursor_visible && o->cursor_w > 0 && o->cursor_h > 0)
				kms_update_drm_cursor(k, o, true);
			return true;
		}
		if (rc == -EBUSY || (rc < 0 && saved_errno == EBUSY)) {
			kms_drain_drm_events_for(k, 50, o);
			return true;
		}
		fprintf(stderr, "venus_guestd: drmModeAtomicCommit out[%u] failed (rc=%d errno=%d); using legacy KMS\n",
			o->output_id, rc, saved_errno);
		o->drm_atomic_ready = false;
		o->drm_atomic_modeset_done = false;
	}

legacy_flip:
	if (!o->drm_crtc_set && k->fn_set_crtc != NULL) {
		uint32_t conn_id = o->drm_connector_id;
		if (k->fn_set_crtc(k->drm_fd, o->drm_crtc_id, fb_id, 0, 0,
		    &conn_id, 1, &o->drm_cur_mode) == 0) {
			o->drm_crtc_set = true;
			if (o->cursor_visible && o->cursor_w > 0 && o->cursor_h > 0)
				kms_update_drm_cursor(k, o, true);
			return true;
		}
		return false;
	}
	if (k->fn_page_flip != NULL) {
		int rc = k->fn_page_flip(k->drm_fd, o->drm_crtc_id, fb_id,
			KMS_DRM_MODE_PAGE_FLIP_EVENT, NULL);
		if (rc == 0) {
			o->drm_flip_pending = true;
			o->drm_flip_submit_ns = monotonic_ns();
			(void)want_vsync;
			return true;
		}
	}
	if (k->fn_set_crtc != NULL) {
		uint32_t conn_id = o->drm_connector_id;
		if (k->fn_set_crtc(k->drm_fd, o->drm_crtc_id, fb_id, 0, 0,
		    &conn_id, 1, &o->drm_cur_mode) == 0) {
			o->drm_crtc_set = true;
			return true;
		}
	}
	return false;
}

static void
kms_destroy_output_vk(struct guestd_state *g, struct kms_output *o)
{
	if (g == NULL || !g->vk_ready || o == NULL)
		return;
	struct vk_funcs *vk = &g->vk;
	if (vk->DeviceWaitIdle != NULL)
		vk->DeviceWaitIdle(g->vk_device);
	if (o->scanout_img != 0) {
		vk->DestroyImage(g->vk_device, o->scanout_img, NULL);
		o->scanout_img = 0;
	}
	if (o->scanout_mem != 0) {
		vk->FreeMemory(g->vk_device, o->scanout_mem, NULL);
		o->scanout_mem = 0;
	}
	o->scanout_w = 0;
	o->scanout_h = 0;
	o->scanout_initialized = false;
}

static void
kms_destroy_staging(struct guestd_state *g, struct kms_state *k)
{
	if (g == NULL || !g->vk_ready || k == NULL)
		return;
	struct vk_funcs *vk = &g->vk;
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
kms_destroy_output_cursor(struct kms_state *k, struct kms_output *o)
{
	if (k == NULL || o == NULL)
		return;
	if (o->drm_cur_ptr != NULL && o->drm_cur_size > 0) {
		munmap(o->drm_cur_ptr, (size_t)o->drm_cur_size);
		o->drm_cur_ptr = NULL;
	}
	if (o->drm_cur_handle != 0 && k->drm_fd >= 0) {
		if (k->fn_set_cursor != NULL && o->drm_crtc_id != 0)
			(void)k->fn_set_cursor(k->drm_fd, o->drm_crtc_id, 0, 0, 0);
		struct kms_drm_destroy_dumb dd;
		dd.handle = o->drm_cur_handle;
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		o->drm_cur_handle = 0;
	}
	o->drm_cur_pitch = 0;
	o->drm_cur_size = 0;
}

static void
kms_destroy_output_drm_fb(struct kms_state *k, struct kms_output *o)
{
	if (k == NULL || o == NULL)
		return;
	if (o->drm_fb_ptr != NULL && o->drm_fb_size > 0) {
		munmap(o->drm_fb_ptr, (size_t)o->drm_fb_size);
		o->drm_fb_ptr = NULL;
	}
	if (o->drm_fb_id != 0 && k->drm_fd >= 0 && k->fn_rm_fb != NULL) {
		(void)k->fn_rm_fb(k->drm_fd, o->drm_fb_id);
		o->drm_fb_id = 0;
	}
	if (o->drm_fb_handle != 0 && k->drm_fd >= 0) {
		struct kms_drm_destroy_dumb dd;
		dd.handle = o->drm_fb_handle;
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		o->drm_fb_handle = 0;
	}
	o->drm_fb_pitch = 0;
	o->drm_fb_size = 0;
	o->drm_fb_w = 0;
	o->drm_fb_h = 0;
	o->drm_crtc_set = false;
}

static bool
kms_ensure_drm_scanout(struct kms_state *k, struct kms_output *o)
{
	if (k == NULL || o == NULL || !k->drm_active || k->drm_fd < 0 ||
	    o->drm_crtc_id == 0 || o->drm_connector_id == 0 ||
	    k->fn_add_fb == NULL || k->fn_set_crtc == NULL)
		return false;

	uint32_t w = o->drm_cur_mode.hdisplay;
	uint32_t h = o->drm_cur_mode.vdisplay;
	if (w == 0 || h == 0)
		return false;

	if (o->drm_fb_ptr != NULL && o->drm_fb_w == w && o->drm_fb_h == h)
		return true;

	kms_destroy_output_drm_fb(k, o);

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

	uint32_t conn_id = o->drm_connector_id;
	if (k->fn_set_crtc(k->drm_fd, o->drm_crtc_id, fb_id, 0, 0,
	    &conn_id, 1, &o->drm_cur_mode) != 0) {
		munmap(ptr, (size_t)creq.size);
		if (k->fn_rm_fb != NULL)
			(void)k->fn_rm_fb(k->drm_fd, fb_id);
		struct kms_drm_destroy_dumb dd = { creq.handle };
		(void)ioctl(k->drm_fd, KMS_DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
		return false;
	}

	o->drm_fb_handle = creq.handle;
	o->drm_fb_id = fb_id;
	o->drm_fb_pitch = creq.pitch;
	o->drm_fb_size = creq.size;
	o->drm_fb_ptr = (uint8_t *)ptr;
	o->drm_fb_w = w;
	o->drm_fb_h = h;
	o->drm_crtc_set = true;
	fprintf(stderr, "venus_guestd: DRM dumb scanout active out[%u] %ux%u pitch=%u fb_id=%u crtc=%u\n",
		o->output_id, w, h, creq.pitch, fb_id, o->drm_crtc_id);
	if (o->cursor_visible && o->cursor_w > 0 && o->cursor_h > 0)
		kms_update_drm_cursor(k, o, true);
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
kms_blit_to_drm_fb(struct kms_state *k, struct kms_output *o,
	const uint8_t *src_base, uint32_t src_w, uint32_t src_h,
	uint32_t src_stride, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh)
{
	if (k == NULL || o == NULL || o->drm_fb_ptr == NULL || src_base == NULL ||
	    src_w == 0 || src_h == 0 || dw == 0 || dh == 0 ||
	    o->drm_fb_w == 0 || o->drm_fb_h == 0)
		return false;

	uint32_t vp_x = 0, vp_y = 0, vp_w = 0, vp_h = 0;
	kms_compute_viewport(src_w, src_h, o->drm_fb_w, o->drm_fb_h,
		&vp_x, &vp_y, &vp_w, &vp_h);

	uint32_t flush_x = 0, flush_y = 0, flush_w = 0, flush_h = 0;

	if (vp_x == 0 && vp_y == 0 && vp_w == src_w && vp_h == src_h) {
		if (dx >= o->drm_fb_w || dy >= o->drm_fb_h)
			return false;
		uint32_t copy_w = dw;
		uint32_t copy_h = dh;
		if (copy_w > o->drm_fb_w - dx)
			copy_w = o->drm_fb_w - dx;
		if (copy_h > o->drm_fb_h - dy)
			copy_h = o->drm_fb_h - dy;
		for (uint32_t y = 0; y < copy_h; y++) {
			memcpy(o->drm_fb_ptr + (size_t)(dy + y) * o->drm_fb_pitch + (size_t)dx * 4U,
				src_base + (size_t)(dy + y) * src_stride + (size_t)dx * 4U,
				(size_t)copy_w * 4U);
		}
		flush_x = dx; flush_y = dy; flush_w = copy_w; flush_h = copy_h;
	} else if (vp_w == src_w * 2U && vp_h == src_h * 2U) {
		uint32_t dst_x = vp_x + dx * 2U;
		uint32_t dst_y = vp_y + dy * 2U;
		uint32_t dst_w = dw * 2U;
		uint32_t dst_h = dh * 2U;
		size_t row_bytes = (size_t)dst_w * 4U;
		for (uint32_t y = 0; y < dh; y++) {
			const uint32_t *srow = (const uint32_t *)(src_base
				+ (size_t)(dy + y) * src_stride + (size_t)dx * 4U);
			uint32_t *drow0 = (uint32_t *)(o->drm_fb_ptr
				+ (size_t)(dst_y + y * 2U) * o->drm_fb_pitch + (size_t)dst_x * 4U);
			uint32_t *drow1 = (uint32_t *)(o->drm_fb_ptr
				+ (size_t)(dst_y + y * 2U + 1U) * o->drm_fb_pitch + (size_t)dst_x * 4U);
			for (uint32_t x = 0; x < dw; x++) {
				uint32_t px = srow[x];
				drow0[x * 2U] = px;
				drow0[x * 2U + 1U] = px;
			}
			memcpy(drow1, drow0, row_bytes);
		}
		flush_x = dst_x; flush_y = dst_y; flush_w = dst_w; flush_h = dst_h;
	} else {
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
			uint8_t *drow_bytes = o->drm_fb_ptr
				+ (size_t)(vp_y + ry) * o->drm_fb_pitch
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

	kms_clflush_rect(o->drm_fb_ptr, (size_t)o->drm_fb_size,
		o->drm_fb_pitch, flush_x, flush_y, flush_w, flush_h);
	if (k->fn_dirty_fb != NULL) {
		uint32_t cx2 = flush_x + flush_w;
		uint32_t cy2 = flush_y + flush_h;
		struct kms_drm_clip_rect clip;
		clip.x1 = (uint16_t)(flush_x <= 65535U ? flush_x : 65535U);
		clip.y1 = (uint16_t)(flush_y <= 65535U ? flush_y : 65535U);
		clip.x2 = (uint16_t)(cx2 <= 65535U ? cx2 : 65535U);
		clip.y2 = (uint16_t)(cy2 <= 65535U ? cy2 : 65535U);
		(void)k->fn_dirty_fb(k->drm_fd, o->drm_fb_id, &clip, 1);
	}
	return true;
}

static void
kms_update_drm_cursor(struct kms_state *k, struct kms_output *o,
	bool pixels_changed)
{
	if (k == NULL || o == NULL || !k->drm_active || k->drm_fd < 0 ||
	    o->drm_crtc_id == 0 || k->fn_set_cursor == NULL ||
	    k->fn_move_cursor == NULL)
		return;

	if (!o->cursor_visible) {
		(void)k->fn_set_cursor(k->drm_fd, o->drm_crtc_id, 0, 0, 0);
		return;
	}

	if (o->drm_cur_ptr == NULL) {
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
		o->drm_cur_handle = creq.handle;
		o->drm_cur_pitch = creq.pitch;
		o->drm_cur_size = creq.size;
		o->drm_cur_ptr = (uint8_t *)ptr;
		pixels_changed = true;
	}

	uint32_t src_out_idx = (!o->has_independent_client && o->output_id > 0)
		? 0U : o->output_id;
	uint32_t log_w = (src_out_idx < VENUS_KMS_MAX_OUTPUTS)
		? k->cfg.outputs[src_out_idx].current_mode.width : 0;
	uint32_t log_h = (src_out_idx < VENUS_KMS_MAX_OUTPUTS)
		? k->cfg.outputs[src_out_idx].current_mode.height : 0;
	uint32_t fb_w = o->dmabuf_active ? o->dmabuf_w
		: (o->drm_fb_w ? o->drm_fb_w : o->drm_cur_mode.hdisplay);
	uint32_t fb_h = o->dmabuf_active ? o->dmabuf_h
		: (o->drm_fb_h ? o->drm_fb_h : o->drm_cur_mode.vdisplay);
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

	uint32_t cw = o->cursor_w <= VENUS_KMS_MAX_CURSOR_DIM ? o->cursor_w : VENUS_KMS_MAX_CURSOR_DIM;
	uint32_t ch = o->cursor_h <= VENUS_KMS_MAX_CURSOR_DIM ? o->cursor_h : VENUS_KMS_MAX_CURSOR_DIM;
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
		memset(o->drm_cur_ptr, 0, (size_t)o->drm_cur_size);
		if (dst_cw == cw && dst_ch == ch) {
			for (uint32_t y = 0; y < ch; y++) {
				memcpy(o->drm_cur_ptr + (size_t)y * o->drm_cur_pitch,
					o->cursor_pixels + (size_t)y * o->cursor_w * 4U,
					(size_t)cw * 4U);
			}
		} else {
			for (uint32_t y = 0; y < dst_ch; y++) {
				uint32_t sy = (uint32_t)(((uint64_t)y * ch) / dst_ch);
				if (sy >= ch)
					sy = ch - 1U;
				const uint32_t *srow = (const uint32_t *)(o->cursor_pixels
					+ (size_t)sy * o->cursor_w * 4U);
				uint32_t *drow = (uint32_t *)(o->drm_cur_ptr
					+ (size_t)y * o->drm_cur_pitch);
				for (uint32_t x = 0; x < dst_cw; x++) {
					uint32_t sx = (uint32_t)(((uint64_t)x * cw) / dst_cw);
					if (sx >= cw)
						sx = cw - 1U;
					drow[x] = srow[sx];
				}
			}
		}
		kms_clflush_rect(o->drm_cur_ptr, (size_t)o->drm_cur_size,
			o->drm_cur_pitch, 0, 0,
			VENUS_KMS_MAX_CURSOR_DIM, VENUS_KMS_MAX_CURSOR_DIM);
		(void)k->fn_set_cursor(k->drm_fd, o->drm_crtc_id,
			o->drm_cur_handle, VENUS_KMS_MAX_CURSOR_DIM,
			VENUS_KMS_MAX_CURSOR_DIM);
	}

	int hot_x = o->cursor_hot_x;
	int hot_y = o->cursor_hot_y;
	if (cw > 0 && ch > 0 && (dst_cw != cw || dst_ch != ch)) {
		hot_x = (int)(((int64_t)hot_x * (int64_t)dst_cw) / (int64_t)cw);
		hot_y = (int)(((int64_t)hot_y * (int64_t)dst_ch) / (int64_t)ch);
	}
	int px = (int)vp_x + (int)(((int64_t)o->cursor_x * (int64_t)vp_w) / (int64_t)log_w) - hot_x;
	int py = (int)vp_y + (int)(((int64_t)o->cursor_y * (int64_t)vp_h) / (int64_t)log_h) - hot_y;
	(void)k->fn_move_cursor(k->drm_fd, o->drm_crtc_id, px, py);
}

static void
guestd_kms_destroy(struct guestd_state *g)
{
	struct kms_state *k = g->kms;
	if (k == NULL)
		return;
	kms_publish_kdl_scanout(g, k, -1, 0, 0, 0, 0);
	for (uint32_t i = 0; i < VENUS_KMS_MAX_OUTPUTS; i++)
		kms_teardown_output(g, k, &k->outputs[i], false);
	kms_destroy_staging(g, k);
	if (k->kdl_disp_mmio != NULL) {
		munmap((void *)(uintptr_t)k->kdl_disp_mmio, 0x4000);
		k->kdl_disp_mmio = NULL;
	}
	if (k->kdl_mmio_fd >= 0) {
		close(k->kdl_mmio_fd);
		k->kdl_mmio_fd = -1;
	}
	if (k->uevent_fd >= 0)
		close(k->uevent_fd);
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
	struct kms_output *o, uint32_t w, uint32_t h)
{
	struct vk_funcs *vk = &g->vk;
	if (!g->vk_ready || o == NULL || vk->CmdCopyBufferToImage == NULL)
		return false;

	VkDeviceSize bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4ULL;

	if (o->scanout_img == 0 || o->scanout_w != w || o->scanout_h != h) {
		kms_destroy_output_vk(g, o);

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

		if (vk->CreateImage(g->vk_device, &ici, NULL, &o->scanout_img) != VK_SUCCESS)
			return false;

		struct VkMemoryRequirements mr;
		vk->GetImageMemoryRequirements(g->vk_device, o->scanout_img, &mr);
		uint32_t mt = vk_find_memory_type(&g->vk_mem_props, mr.memoryTypeBits,
			VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (mt == UINT32_MAX)
			mt = vk_find_memory_type(&g->vk_mem_props, mr.memoryTypeBits, 0);
		if (mt == UINT32_MAX) {
			kms_destroy_output_vk(g, o);
			return false;
		}
		struct VkMemoryAllocateInfo mai;
		memset(&mai, 0, sizeof(mai));
		mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		mai.allocationSize = mr.size;
		mai.memoryTypeIndex = mt;
		if (vk->AllocateMemory(g->vk_device, &mai, NULL, &o->scanout_mem) != VK_SUCCESS ||
		    vk->BindImageMemory(g->vk_device, o->scanout_img, o->scanout_mem, 0) != VK_SUCCESS) {
			kms_destroy_output_vk(g, o);
			return false;
		}
		o->scanout_w = w;
		o->scanout_h = h;
		o->scanout_initialized = false;
	}

	if (k->stg_buf == 0 || k->stg_cap < bytes) {
		kms_destroy_staging(g, k);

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
			kms_destroy_staging(g, k);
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
			kms_destroy_staging(g, k);
			return false;
		}
		k->stg_cap = bytes;
	}
	return true;
}

static void
guestd_kms_emit_hotplug_event(struct guestd_state *g)
{
	if (g == NULL || g->kms == NULL)
		return;
	struct kms_state *k = g->kms;
	k->hotplug_seq++;

	uint32_t conn_mask = 0;
	uint32_t act_mask = 0;
	for (uint32_t i = 0; i < k->cfg.output_count && i < VENUS_KMS_MAX_OUTPUTS; i++) {
		if ((k->cfg.outputs[i].flags & VENUS_KMS_OUT_CONNECTED) != 0)
			conn_mask |= (1U << i);
		if ((k->cfg.outputs[i].flags & VENUS_KMS_OUT_ACTIVE) != 0)
			act_mask |= (1U << i);
	}

	if (g->channels[0].hdr != NULL)
		venus_atomic_store_rel(&g->channels[0].hdr->kms_hotplug_seq, k->hotplug_seq);

	if (g->channels[0].active) {
		struct venus_msg_header ev_hdr;
		struct venus_evt_kms_hotplug ev;
		memset(&ev_hdr, 0, sizeof(ev_hdr));
		memset(&ev, 0, sizeof(ev));
		ev_hdr.opcode = VENUS_EVT_KMS_HOTPLUG;
		ev_hdr.status = VENUS_OK;
		ev.hotplug_seq = k->hotplug_seq;
		ev.output_count = k->cfg.output_count;
		ev.connected_mask = conn_mask;
		ev.active_mask = act_mask;
		ev.primary_output = k->cfg.primary_output;
		guestd_push_g2h_ch(g, 0, &ev_hdr, &ev, sizeof(ev));
	}
}

static void
guestd_kms_handle_hotplug(struct guestd_state *g)
{
	if (g == NULL || g->kms == NULL || !g->kms->drm_active)
		return;
	guestd_kms_worker_wait_idle(g);
	(void)kms_probe_drm_outputs(g, g->kms, true);
	guestd_kms_emit_hotplug_event(g);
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

	struct kms_state *k = g->kms;
	if (cmd.output_id >= k->cfg.output_count || cmd.output_id >= VENUS_KMS_MAX_OUTPUTS ||
	    !k->outputs[cmd.output_id].active) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct venus_kms_output_info *oi = &k->cfg.outputs[cmd.output_id];
	struct kms_output *ko = &k->outputs[cmd.output_id];
	if (cmd.output_id > 0)
		ko->has_independent_client = true;

	if (cmd.width > 0 && cmd.height > 0) {
		if (cmd.width < 64 || cmd.width > 8192 || cmd.height < 64 || cmd.height > 8192) {
			send_generic_reply(g, req, VENUS_ERR_INVALID);
			return;
		}
		struct kms_drm_mode_info prev_mode = ko->drm_cur_mode;
		bool matched = false;
		for (uint32_t i = 0; i < oi->mode_count && i < VENUS_KMS_MAX_MODES; i++) {
			if (oi->modes[i].width == cmd.width && oi->modes[i].height == cmd.height &&
			    (cmd.refresh_mhz == 0 || oi->modes[i].refresh_mhz == cmd.refresh_mhz)) {
				oi->current_mode = oi->modes[i];
				if (ko->drm_mode_count > 0) {
					if (i < ko->drm_mode_count)
						ko->drm_cur_mode = ko->drm_modes[i];
					else
						ko->drm_cur_mode = ko->drm_modes[0];
				}
				matched = true;
				break;
			}
		}
		if (!matched) {
			oi->current_mode.width = cmd.width;
			oi->current_mode.height = cmd.height;
			oi->current_mode.refresh_mhz = cmd.refresh_mhz ? cmd.refresh_mhz : 60000U;
			if (ko->drm_mode_count > 0)
				ko->drm_cur_mode = ko->drm_modes[0];
		}
		if (memcmp(&prev_mode, &ko->drm_cur_mode, sizeof(prev_mode)) != 0) {
			ko->drm_atomic_modeset_done = false;
			ko->drm_crtc_set = false;
		}
		ko->scanout_initialized = false;
		ko->vk_scanout_dirty = true;
		for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++) {
			ko->dmabuf_slots[si].border_dirty = true;
			kms_slot_mark_full(&ko->dmabuf_slots[si]);
		}
		if (k->drm_active) {
			if (ko->drm_fb_ptr != NULL && ko->drm_fb_size > 0) {
				memset(ko->drm_fb_ptr, 0, (size_t)ko->drm_fb_size);
				kms_clflush_rect(ko->drm_fb_ptr, (size_t)ko->drm_fb_size,
					ko->drm_fb_pitch, 0, 0, ko->drm_fb_w, ko->drm_fb_h);
			}
			kms_update_drm_cursor(k, ko, true);
		}
	}
	if (cmd.dpms_state != 0) {
		uint32_t prev_dpms = oi->dpms_state;
		oi->dpms_state = cmd.dpms_state;
		bool turning_off = (cmd.dpms_state == VENUS_KMS_DPMS_OFF ||
			cmd.dpms_state == VENUS_KMS_DPMS_SUSPEND ||
			cmd.dpms_state == VENUS_KMS_DPMS_STAND_BY);
		if (turning_off) {
			if (cmd.output_id == 0) {
				kms_save_and_blank_backlight(k);
				kms_publish_kdl_scanout(g, k, -1, 0, 0, 0, 0);
			}
			if (k->drm_active) {
				kms_blank_output(k, ko);
				if (cmd.output_id == 0) {
					for (uint32_t j = 1; j < k->cfg.output_count && j < VENUS_KMS_MAX_OUTPUTS; j++) {
						struct kms_output *mo = &k->outputs[j];
						if (mo->active && !mo->has_independent_client)
							kms_blank_output(k, mo);
					}
				}
			}
		} else if (cmd.dpms_state == VENUS_KMS_DPMS_REDUCED_ON) {
			/* Clamshell mode: power off internal panel (output 0), keep external outputs ON */
			if (cmd.output_id == 0) {
				kms_save_and_blank_backlight(k);
				if (k->drm_active)
					kms_blank_output(k, ko);
			}
		} else if (cmd.dpms_state == VENUS_KMS_DPMS_ON) {
			if (prev_dpms != VENUS_KMS_DPMS_ON) {
				kms_mark_output_for_modeset(ko);
				if (cmd.output_id == 0) {
					for (uint32_t j = 1; j < k->cfg.output_count && j < VENUS_KMS_MAX_OUTPUTS; j++) {
						struct kms_output *mo = &k->outputs[j];
						if (mo->active && !mo->has_independent_client)
							kms_mark_output_for_modeset(mo);
					}
				}
			}
			if (cmd.output_id == 0 && cmd.brightness_milli == 0)
				kms_restore_backlight(k);
		}
	}
	if (cmd.vrr_enable == 1U && (oi->flags & VENUS_KMS_OUT_VRR_CAPABLE) != 0)
		oi->flags |= VENUS_KMS_OUT_VRR_ENABLED;
	else if (cmd.vrr_enable == 0U)
		oi->flags &= ~VENUS_KMS_OUT_VRR_ENABLED;

	if (cmd.output_id == 0 && cmd.brightness_milli >= 1U &&
	    cmd.brightness_milli <= 1001U &&
	    k->backlight_max > 0 && k->backlight_path[0] != '\0') {
		uint32_t permille = cmd.brightness_milli - 1U;
		uint32_t level = (uint32_t)(((uint64_t)permille * k->backlight_max + 500ULL) / 1000ULL);
		k->backlight_saved = false;
		kms_write_backlight_raw(k, level);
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

	struct kms_state *k = g->kms;
	if (cmd.output_id >= k->cfg.output_count || cmd.output_id >= VENUS_KMS_MAX_OUTPUTS ||
	    !k->outputs[cmd.output_id].active) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

	struct kms_output *o = &k->outputs[cmd.output_id];
	bool was_visible = o->cursor_visible;
	bool pixels_changed = false;
	if (cmd.cursor_resource_id != 0) {
		if (cmd.width == 0 || cmd.height == 0 ||
		    cmd.width > VENUS_KMS_MAX_CURSOR_DIM ||
		    cmd.height > VENUS_KMS_MAX_CURSOR_DIM) {
			send_generic_reply(g, req, VENUS_ERR_INVALID);
			return;
		}
		uint64_t cbytes = (uint64_t)cmd.width * (uint64_t)cmd.height * 4ULL;
		if (!guestd_shm_range_valid_ch(g, 0, cmd.cursor_shm_offset, cbytes)) {
			send_generic_reply(g, req, VENUS_ERR_INVALID);
			return;
		}
		memcpy(o->cursor_pixels, g->channels[0].shm_base + cmd.cursor_shm_offset,
			(size_t)cbytes);
		o->cursor_w = cmd.width;
		o->cursor_h = cmd.height;
		o->cursor_hot_x = cmd.hot_x;
		o->cursor_hot_y = cmd.hot_y;
		pixels_changed = true;
	}
	o->cursor_visible = (cmd.visible != 0);
	o->cursor_x = cmd.x;
	o->cursor_y = cmd.y;

	if (k->drm_active && !k->suspended) {
		bool out0_reduced = (cmd.output_id == 0 &&
			k->cfg.outputs[0].dpms_state == VENUS_KMS_DPMS_REDUCED_ON);
		if (!out0_reduced) {
			kms_update_drm_cursor(k, o,
				pixels_changed || (!was_visible && o->cursor_visible));
		}
		/* Mirror cursor to any secondary outputs not driven by an independent client */
		if (cmd.output_id == 0) {
			for (uint32_t j = 1; j < k->cfg.output_count && j < VENUS_KMS_MAX_OUTPUTS; j++) {
				struct kms_output *mo = &k->outputs[j];
				if (!mo->active || !mo->connected || mo->has_independent_client)
					continue;
				bool m_was = mo->cursor_visible;
				mo->cursor_visible = o->cursor_visible;
				mo->cursor_x = o->cursor_x;
				mo->cursor_y = o->cursor_y;
				if (pixels_changed || mo->cursor_w != o->cursor_w || mo->cursor_h != o->cursor_h) {
					mo->cursor_w = o->cursor_w;
					mo->cursor_h = o->cursor_h;
					mo->cursor_hot_x = o->cursor_hot_x;
					mo->cursor_hot_y = o->cursor_hot_y;
					memcpy(mo->cursor_pixels, o->cursor_pixels, sizeof(mo->cursor_pixels));
				}
				kms_update_drm_cursor(k, mo, pixels_changed || (!m_was && mo->cursor_visible));
			}
		}
	}
	send_generic_reply(g, req, VENUS_OK);
}

/*
 * Loopback-only TDD command to simulate external display hotplug/unplug
 * deterministically without requiring physical DRM connectors.
 * Rejected with VENUS_ERR_PERM on real hardware PCI transport.
 */
static void
guestd_handle_kms_hotplug_test(struct guestd_state *g,
	const struct venus_msg_header *req, const uint8_t *payload)
{
	if (!g->loopback) {
		send_generic_reply(g, req, VENUS_ERR_PERM);
		return;
	}
	if (g->kms == NULL)
		guestd_kms_init(g);
	if (g->kms == NULL || req->payload_size < sizeof(struct venus_cmd_kms_hotplug_test)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	guestd_kms_worker_wait_idle(g);
	struct venus_cmd_kms_hotplug_test cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	struct kms_state *k = g->kms;
	if (cmd.action == VENUS_KMS_HOTPLUG_TEST_ADD) {
		if (k->cfg.output_count >= VENUS_KMS_MAX_OUTPUTS) {
			send_generic_reply(g, req, VENUS_ERR_NOSPC);
			return;
		}
		uint32_t idx = k->cfg.output_count;
		uint32_t cid = ++k->next_virtual_conn_id;
		kms_populate_virtual_output_slot(k, idx, cid,
			cmd.width ? cmd.width : 2560U,
			cmd.height ? cmd.height : 1440U,
			cmd.refresh_mhz ? cmd.refresh_mhz : 60000U,
			cmd.flags);
		k->cfg.output_count = idx + 1U;
		guestd_kms_emit_hotplug_event(g);
		send_generic_reply(g, req, VENUS_OK);
		return;
	}
	if (cmd.action == VENUS_KMS_HOTPLUG_TEST_REMOVE) {
		if (cmd.output_id == 0 || cmd.output_id >= k->cfg.output_count ||
		    cmd.output_id >= VENUS_KMS_MAX_OUTPUTS) {
			send_generic_reply(g, req, VENUS_ERR_INVALID);
			return;
		}
		kms_teardown_output(g, k, &k->outputs[cmd.output_id], false);
		for (uint32_t i = cmd.output_id; i + 1U < k->cfg.output_count; i++) {
			k->outputs[i] = k->outputs[i + 1U];
			k->outputs[i].output_id = i;
			k->cfg.outputs[i] = k->cfg.outputs[i + 1U];
			k->cfg.outputs[i].output_id = i;
		}
		uint32_t last = k->cfg.output_count - 1U;
		memset(&k->outputs[last], 0, sizeof(k->outputs[last]));
		memset(&k->cfg.outputs[last], 0, sizeof(k->cfg.outputs[last]));
		k->cfg.output_count = last;
		guestd_kms_emit_hotplug_event(g);
		send_generic_reply(g, req, VENUS_OK);
		return;
	}
	if (cmd.action == VENUS_KMS_HOTPLUG_TEST_REPROBE) {
		guestd_kms_emit_hotplug_event(g);
		send_generic_reply(g, req, VENUS_OK);
		return;
	}
	send_generic_reply(g, req, VENUS_ERR_INVALID);
}

/* Helper: GPU-scale src_img onto dst_out's next DMA-BUF scanout slot and flip */
static void
kms_mirror_vk_to_output(struct guestd_state *g, struct kms_state *k,
	VkImage src_img, uint32_t src_w, uint32_t src_h,
	struct kms_output *dst_out, bool want_vsync)
{
	if (g == NULL || k == NULL || dst_out == NULL || src_img == 0 ||
	    src_w == 0 || src_h == 0 || src_w > 8192U || src_h > 8192U ||
	    !kms_ensure_dmabuf_scanout(g, k, dst_out))
		return;

	struct kms_dmabuf_slot *slot = &dst_out->dmabuf_slots[dst_out->dmabuf_next];
	if (dst_out->drm_flip_pending)
		kms_drain_drm_events_for(k, 50, dst_out);

	struct vk_funcs *vk = &g->vk;
	if (vk->CmdBlitImage == NULL)
		return;

	uint32_t vp_x = 0, vp_y = 0, vp_w = dst_out->dmabuf_w, vp_h = dst_out->dmabuf_h;
	kms_compute_viewport(src_w, src_h, dst_out->dmabuf_w, dst_out->dmabuf_h,
		&vp_x, &vp_y, &vp_w, &vp_h);

	pthread_mutex_lock(&g->vk_lock);
	VkCommandBuffer cb = NULL;
	VkResult vr = guestd_vk_begin_reusable(g, &cb);
	if (vr == VK_SUCCESS) {
		struct VkImageMemoryBarrier imb;
		memset(&imb, 0, sizeof(imb));
		imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		imb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		imb.oldLayout = slot->initialized
			? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
		imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imb.image = slot->img;
		imb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imb.subresourceRange.levelCount = 1;
		imb.subresourceRange.layerCount = 1;
		vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);

		if ((!slot->initialized || slot->border_dirty) &&
		    (vp_x > 0 || vp_y > 0 || vp_w < dst_out->dmabuf_w || vp_h < dst_out->dmabuf_h) &&
		    vk->CmdClearColorImage != NULL) {
			union VkClearColorValue black;
			memset(&black, 0, sizeof(black));
			black.float32[3] = 1.0f;
			struct VkImageSubresourceRange rng;
			memset(&rng, 0, sizeof(rng));
			rng.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			rng.levelCount = 1;
			rng.layerCount = 1;
			vk->CmdClearColorImage(cb, slot->img,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
			imb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			imb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			imb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);
			slot->border_dirty = false;
		}

		bool exact_1x = (vp_x == 0 && vp_y == 0 && vp_w == src_w && vp_h == src_h);
		bool exact_2x = (vp_w == src_w * 2U && vp_h == src_h * 2U);
		int filter = (exact_1x || exact_2x) ? 0 : 1;
		struct VkImageBlit sblit;
		memset(&sblit, 0, sizeof(sblit));
		sblit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		sblit.srcSubresource.layerCount = 1;
		sblit.srcOffsets[1].x = (int32_t)src_w;
		sblit.srcOffsets[1].y = (int32_t)src_h;
		sblit.srcOffsets[1].z = 1;
		sblit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		sblit.dstSubresource.layerCount = 1;
		sblit.dstOffsets[0].x = (int32_t)vp_x;
		sblit.dstOffsets[0].y = (int32_t)vp_y;
		sblit.dstOffsets[1].x = (int32_t)(vp_x + vp_w);
		sblit.dstOffsets[1].y = (int32_t)(vp_y + vp_h);
		sblit.dstOffsets[1].z = 1;
		vk->CmdBlitImage(cb, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			slot->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &sblit, filter);

		imb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		imb.dstAccessMask = 0;
		imb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		imb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
		vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &imb);
		vr = vk->EndCommandBuffer(cb);
	}
	if (vr == VK_SUCCESS)
		vr = guestd_vk_submit_reusable(g);
	pthread_mutex_unlock(&g->vk_lock);

	if (vr == VK_SUCCESS) {
		slot->initialized = true;
		slot->dirty_full = false;
		slot->dirty_valid = false;
		if (kms_drm_flip_fb(k, dst_out, slot->fb_id, want_vsync))
			dst_out->dmabuf_next = (dst_out->dmabuf_next + 1U) % KMS_DMABUF_SLOTS;
	}
}

static void
guestd_kms_present_frame_exec(struct guestd_state *g,
	const struct venus_msg_header *req,
	const struct venus_cmd_kms_present_frame *cmd_in)
{
	struct kms_state *k = g->kms;
	struct venus_cmd_kms_present_frame cmd = *cmd_in;
	const uint8_t *ch0_shm = g->channels[0].shm_base;

	if (cmd.output_id >= VENUS_KMS_MAX_OUTPUTS || !k->outputs[cmd.output_id].active) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	struct kms_output *o = &k->outputs[cmd.output_id];
	if (cmd.output_id > 0)
		o->has_independent_client = true;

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

	bool dmabuf_ready = (k->drm_active &&
	    (cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) == 0)
		? kms_ensure_dmabuf_scanout(g, k, o) : false;
	bool drm_ready = (!dmabuf_ready && k->drm_active)
		? kms_ensure_drm_scanout(k, o) : false;
	bool want_readback_to_drm = (drm_ready && cmd.overlay_count > 0);

	if (!dmabuf_ready && drm_ready && cmd.overlay_count == 0 &&
	    (cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) == 0) {
		if (!o->scanout_initialized) {
			dx = 0; dy = 0;
			dw = cmd.desktop_width;
			dh = cmd.desktop_height;
		}
		const uint8_t *shm_src = ch0_shm + cmd.desktop_shm_offset;
		drm_flipped = kms_blit_to_drm_fb(k, o, shm_src,
			cmd.desktop_width, cmd.desktop_height, cmd.desktop_stride,
			dx, dy, dw, dh);
		if (drm_flipped && cmd.output_id == 0) {
			kms_publish_kdl_scanout(g, k, (int)o->drm_crtc_index,
				o->drm_fb_w, o->drm_fb_h, o->drm_fb_pitch, 32U);
		}
		o->scanout_initialized = true;
		o->vk_scanout_dirty = true;

		/* Auto-mirror 2D fallback to secondary outputs without independent clients */
		if (cmd.output_id == 0) {
			for (uint32_t j = 1; j < k->cfg.output_count && j < VENUS_KMS_MAX_OUTPUTS; j++) {
				struct kms_output *mo = &k->outputs[j];
				if (!mo->active || !mo->connected || mo->has_independent_client)
					continue;
				if (kms_ensure_drm_scanout(k, mo)) {
					(void)kms_blit_to_drm_fb(k, mo, shm_src,
						cmd.desktop_width, cmd.desktop_height, cmd.desktop_stride,
						0, 0, cmd.desktop_width, cmd.desktop_height);
				}
			}
		}
	} else if (kms_ensure_vk_targets(g, k, o, cmd.desktop_width, cmd.desktop_height)) {
		struct vk_funcs *vk = &g->vk;
		struct kms_dmabuf_slot *flip_slot = dmabuf_ready
			? &o->dmabuf_slots[o->dmabuf_next] : NULL;
		if (!o->scanout_initialized || o->vk_scanout_dirty) {
			dx = 0; dy = 0;
			dw = cmd.desktop_width;
			dh = cmd.desktop_height;
			for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++)
				kms_slot_mark_full(&o->dmabuf_slots[si]);
		}
		const uint8_t *shm_src = ch0_shm + cmd.desktop_shm_offset;
		uint8_t *stg_dst = (uint8_t *)k->stg_ptr;
		for (uint32_t y = 0; y < dh; y++) {
			memcpy(stg_dst + (size_t)y * dw * 4U,
				shm_src + (size_t)(dy + y) * cmd.desktop_stride + (size_t)dx * 4U,
				(size_t)dw * 4U);
		}
		if (flip_slot != NULL && o->drm_flip_pending)
			kms_drain_drm_events_for(k, 50, o);

		if (flip_slot != NULL) {
			bool ov_geom_changed = (cmd.overlay_count != o->last_overlay_count);
			if (!ov_geom_changed) {
				for (uint32_t oi = 0; oi < cmd.overlay_count; oi++) {
					if (cmd.overlays[oi].dst_x != o->last_ov_x[oi] ||
					    cmd.overlays[oi].dst_y != o->last_ov_y[oi] ||
					    cmd.overlays[oi].dst_w != o->last_ov_w[oi] ||
					    cmd.overlays[oi].dst_h != o->last_ov_h[oi]) {
						ov_geom_changed = true;
						break;
					}
				}
			}
			for (uint32_t si = 0; si < KMS_DMABUF_SLOTS; si++) {
				if (ov_geom_changed) {
					kms_slot_mark_full(&o->dmabuf_slots[si]);
				} else {
					kms_slot_mark_dirty(&o->dmabuf_slots[si], dx, dy, dw, dh);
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
							kms_slot_mark_dirty(&o->dmabuf_slots[si],
								(uint32_t)ox0, (uint32_t)oy0,
								(uint32_t)(ox1 - ox0), (uint32_t)(oy1 - oy0));
						}
					}
				}
			}
			o->last_overlay_count = cmd.overlay_count;
			for (uint32_t oi = 0; oi < cmd.overlay_count && oi < VENUS_KMS_MAX_OVERLAYS; oi++) {
				o->last_ov_x[oi] = cmd.overlays[oi].dst_x;
				o->last_ov_y[oi] = cmd.overlays[oi].dst_y;
				o->last_ov_w[oi] = cmd.overlays[oi].dst_w;
				o->last_ov_h[oi] = cmd.overlays[oi].dst_h;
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
			struct VkImageMemoryBarrier imb;
			memset(&imb, 0, sizeof(imb));
			imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			imb.srcAccessMask = 0;
			imb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			imb.oldLayout = o->scanout_initialized
				? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
				: VK_IMAGE_LAYOUT_UNDEFINED;
			imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imb.image = o->scanout_img;
			imb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			imb.subresourceRange.levelCount = 1;
			imb.subresourceRange.layerCount = 1;
			vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);

			struct VkBufferImageCopy reg;
			memset(&reg, 0, sizeof(reg));
			reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			reg.imageSubresource.layerCount = 1;
			reg.imageOffset.x = (int32_t)dx;
			reg.imageOffset.y = (int32_t)dy;
			reg.imageExtent.width = dw;
			reg.imageExtent.height = dh;
			reg.imageExtent.depth = 1;
			vk->CmdCopyBufferToImage(cb, k->stg_buf, o->scanout_img,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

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
						? 0 : 1;
					vk->CmdBlitImage(cb, src_img,
						src_img_layout,
						o->scanout_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						1, &blit, ov_filter);
					overlays_done++;
				}
			}

			memset(&imb, 0, sizeof(imb));
			imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			imb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			imb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			imb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			imb.image = o->scanout_img;
			imb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			imb.subresourceRange.levelCount = 1;
			imb.subresourceRange.layerCount = 1;
			vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);

			if (flip_slot != NULL && vk->CmdBlitImage != NULL) {
				uint32_t vp_x = 0, vp_y = 0, vp_w = o->dmabuf_w, vp_h = o->dmabuf_h;
				kms_compute_viewport(cmd.desktop_width, cmd.desktop_height,
					o->dmabuf_w, o->dmabuf_h, &vp_x, &vp_y, &vp_w, &vp_h);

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
				      (vp_x > 0 || vp_y > 0 || vp_w < o->dmabuf_w || vp_h < o->dmabuf_h))) &&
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
				    vp_w == o->dmabuf_w && vp_h == o->dmabuf_h);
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

				if (exact_1x && !o->dmabuf_10bit && vk->CmdCopyImage != NULL) {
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
					vk->CmdCopyImage(cb, o->scanout_img,
						VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
						flip_slot->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						1, &icopy);
				} else {
					int filter = (exact_1x || exact_2x) ? 0 : 1;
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
					vk->CmdBlitImage(cb, o->scanout_img,
						VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
						flip_slot->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						1, &sblit, filter);
				}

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

			if ((cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) != 0 ||
			    want_readback_to_drm) {
				struct VkBufferImageCopy rb;
				memset(&rb, 0, sizeof(rb));
				rb.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				rb.imageSubresource.layerCount = 1;
				rb.imageExtent.width = cmd.desktop_width;
				rb.imageExtent.height = cmd.desktop_height;
				rb.imageExtent.depth = 1;
				vk->CmdCopyImageToBuffer(cb, o->scanout_img,
					VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
					k->stg_buf, 1, &rb);
			}
			vr = vk->EndCommandBuffer(cb);
		}
		if (vr == VK_SUCCESS)
			vr = guestd_vk_submit_reusable(g);
		pthread_mutex_unlock(&g->vk_lock);

		if (vr == VK_SUCCESS) {
			o->scanout_initialized = true;
			o->vk_scanout_dirty = false;
			used_gpu = 1U;
			bool clamshell_blank_out0 = (cmd.output_id == 0 &&
				k->cfg.outputs[0].dpms_state == VENUS_KMS_DPMS_REDUCED_ON);
			if (!clamshell_blank_out0 && flip_slot != NULL) {
				flip_slot->initialized = true;
				flip_slot->dirty_full = false;
				flip_slot->dirty_valid = false;
				bool want_vsync = (cmd.flags & VENUS_KMS_PRESENT_VSYNC) != 0;
				drm_flipped = kms_drm_flip_fb(k, o, flip_slot->fb_id, want_vsync);
				if (drm_flipped) {
					o->dmabuf_next = (o->dmabuf_next + 1U) % KMS_DMABUF_SLOTS;
					if (cmd.output_id == 0) {
						kms_publish_kdl_scanout(g, k, (int)o->drm_crtc_index,
							o->dmabuf_w, o->dmabuf_h,
							flip_slot->pitch, o->dmabuf_10bit ? 30U : 32U);
					}
				} else {
					fprintf(stderr, "venus_guestd: DMA-BUF page flip failed on out[%u]; using dumb-buffer fallback\n",
						o->output_id);
					kms_destroy_output_dmabuf(g, k, o);
					o->dmabuf_failed = true;
					o->vk_scanout_dirty = true;
				}
			} else if (!clamshell_blank_out0 && want_readback_to_drm && k->stg_ptr != NULL && o->drm_fb_ptr != NULL) {
				drm_flipped = kms_blit_to_drm_fb(k, o, (const uint8_t *)k->stg_ptr,
					cmd.desktop_width, cmd.desktop_height,
					cmd.desktop_width * 4U,
					0, 0, cmd.desktop_width, cmd.desktop_height);
				if (drm_flipped && cmd.output_id == 0) {
					kms_publish_kdl_scanout(g, k, (int)o->drm_crtc_index,
						o->drm_fb_w, o->drm_fb_h, o->drm_fb_pitch, 32U);
				}
			} else if (clamshell_blank_out0) {
				kms_publish_kdl_scanout(g, k, -1, 0, 0, 0, 0);
			}

			/* Auto-mirror composited VRAM image to secondary DRM outputs */
			if (cmd.output_id == 0 && k->drm_active &&
			    (cmd.flags & VENUS_KMS_PRESENT_READBACK_CRC) == 0) {
				bool want_vsync = (cmd.flags & VENUS_KMS_PRESENT_VSYNC) != 0;
				for (uint32_t j = 1; j < k->cfg.output_count && j < VENUS_KMS_MAX_OUTPUTS; j++) {
					struct kms_output *mo = &k->outputs[j];
					if (!mo->active || !mo->connected || mo->has_independent_client)
						continue;
					kms_mirror_vk_to_output(g, k, o->scanout_img,
						cmd.desktop_width, cmd.desktop_height, mo, want_vsync);
					if (clamshell_blank_out0)
						drm_flipped = true;
				}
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
	rsp.vblank_time_ns = (o->last_vblank_ns != 0) ? o->last_vblank_ns : t1;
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
	    cmd.output_id >= VENUS_KMS_MAX_OUTPUTS ||
	    !k->outputs[cmd.output_id].active ||
	    cmd.desktop_width == 0 || cmd.desktop_height == 0 ||
	    cmd.desktop_width > 8192U || cmd.desktop_height > 8192U ||
	    (uint64_t)cmd.desktop_stride < row_bytes ||
	    cmd.overlay_count > VENUS_KMS_MAX_OVERLAYS ||
	    !guestd_shm_range_valid_ch(g, 0, cmd.desktop_shm_offset, total_shm)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}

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

	struct kms_state *k = g->kms;
	uint64_t t0 = monotonic_ns();
	if (cmd.command == VENUS_POWER_CMD_SUSPEND) {
		if (!k->suspended) {
			if (kms_drm_flip_pending(k))
				kms_drain_drm_events(k, 25);
			if (g->vk_ready && g->vk.DeviceWaitIdle != NULL)
				g->vk.DeviceWaitIdle(g->vk_device);
			kms_save_and_blank_backlight(k);
			kms_publish_kdl_scanout(g, k, -1, 0, 0, 0, 0);
			if (k->drm_active) {
				for (uint32_t oi = 0; oi < VENUS_KMS_MAX_OUTPUTS; oi++) {
					if (k->outputs[oi].active)
						kms_blank_output(k, &k->outputs[oi]);
				}
			}
			k->suspended = true;
		}
	} else if (cmd.command == VENUS_POWER_CMD_RESUME) {
		k->suspended = false;
		for (uint32_t oi = 0; oi < VENUS_KMS_MAX_OUTPUTS; oi++)
			kms_mark_output_for_modeset(&k->outputs[oi]);
		if (k->cfg.output_count > 0 &&
		    k->cfg.outputs[0].dpms_state == VENUS_KMS_DPMS_ON) {
			kms_restore_backlight(k);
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
	rsp.suspended = k->suspended ? 1U : 0U;
	rsp.active_contexts = active_ctxs;
	rsp.transition_ns = (t1 >= t0) ? (t1 - t0) : 0;
	guestd_push_g2h(g, &rsp_hdr, &rsp, sizeof(rsp));
}

static void
kms_color_temp_to_rgb(uint32_t kelvin, double *out_r, double *out_g, double *out_b)
{
	if (kelvin < 1000U)
		kelvin = 1000U;
	if (kelvin > 10000U)
		kelvin = 10000U;

	double r = 1.0, g = 1.0, b = 1.0;
	if (kelvin != 6500U) {
		double t = (double)kelvin / 100.0;
		if (t <= 66.0) {
			r = 255.0;
			g = 99.4708025861 * log(t) - 161.1195681661;
			b = (t <= 19.0) ? 0.0
				: (138.5177312231 * log(t - 10.0) - 305.0447927307);
		} else {
			r = 329.698727446 * pow(t - 60.0, -0.1332047592);
			g = 288.1221695283 * pow(t - 60.0, -0.0755148492);
			b = 255.0;
		}
		if (r < 0.0) r = 0.0;
		if (r > 255.0) r = 255.0;
		if (g < 0.0) g = 0.0;
		if (g > 255.0) g = 255.0;
		if (b < 0.0) b = 0.0;
		if (b > 255.0) b = 255.0;
		r /= 255.0;
		g /= 255.0;
		b /= 255.0;
	}
	*out_r = r;
	*out_g = g;
	*out_b = b;
}

static uint16_t
kms_clamp_u16(double v)
{
	if (v <= 0.0)
		return 0U;
	if (v >= 65535.0)
		return 65535U;
	return (uint16_t)(v + 0.5);
}

static void
kms_apply_output_color(struct kms_state *k, struct kms_output *o)
{
	if (k == NULL || o == NULL || !o->active || !k->drm_active ||
	    k->drm_fd < 0 || !o->drm_atomic_ready ||
	    k->fn_create_prop_blob == NULL || k->fn_destroy_prop_blob == NULL ||
	    k->fn_atomic_alloc == NULL || k->fn_atomic_add_prop == NULL ||
	    k->fn_atomic_commit == NULL || k->fn_atomic_free == NULL)
		return;

	/* 1. Build GAMMA_LUT blob if CRTC supports it */
	uint32_t new_gamma_blob = 0;
	bool want_gamma = (o->has_custom_lut || o->color_temp_k != 6500U ||
		o->gamma_x1000 != 1000U);
	if (o->prop_crtc_gamma_lut != 0 && o->gamma_lut_size > 1U && want_gamma) {
		uint32_t sz = o->gamma_lut_size;
		struct kms_drm_color_lut *lut =
			(struct kms_drm_color_lut *)calloc(sz, sizeof(*lut));
		if (lut != NULL) {
			double tr = 1.0, tg = 1.0, tb = 1.0;
			kms_color_temp_to_rgb(o->color_temp_k ? o->color_temp_k : 6500U,
				&tr, &tg, &tb);
			double inv_gamma = (o->gamma_x1000 >= 500U && o->gamma_x1000 <= 3000U)
				? (1000.0 / (double)o->gamma_x1000) : 1.0;

			for (uint32_t i = 0; i < sz; i++) {
				double norm = (double)i / (double)(sz - 1U);
				double rv, gv, bv;
				if (o->has_custom_lut) {
					double pos = norm * (double)(VENUS_KMS_GAMMA_LUT_ENTRIES - 1U);
					uint32_t i0 = (uint32_t)pos;
					uint32_t i1 = (i0 + 1U < VENUS_KMS_GAMMA_LUT_ENTRIES) ? (i0 + 1U) : i0;
					double frac = pos - (double)i0;
					rv = ((double)o->custom_lut[i0].red * (1.0 - frac)
						+ (double)o->custom_lut[i1].red * frac) / 65535.0;
					gv = ((double)o->custom_lut[i0].green * (1.0 - frac)
						+ (double)o->custom_lut[i1].green * frac) / 65535.0;
					bv = ((double)o->custom_lut[i0].blue * (1.0 - frac)
						+ (double)o->custom_lut[i1].blue * frac) / 65535.0;
				} else {
					double base = (inv_gamma == 1.0) ? norm : pow(norm, inv_gamma);
					rv = base;
					gv = base;
					bv = base;
				}
				lut[i].red = kms_clamp_u16(rv * tr * 65535.0);
				lut[i].green = kms_clamp_u16(gv * tg * 65535.0);
				lut[i].blue = kms_clamp_u16(bv * tb * 65535.0);
				lut[i].reserved = 0;
			}
			(void)k->fn_create_prop_blob(k->drm_fd, lut,
				(size_t)sz * sizeof(*lut), &new_gamma_blob);
			free(lut);
		}
	}

	/* 2. Build CTM blob if CRTC supports it */
	uint32_t new_ctm_blob = 0;
	if (o->prop_crtc_ctm != 0 && o->has_ctm) {
		struct kms_drm_color_ctm ctm;
		memcpy(ctm.matrix, o->color_ctm, sizeof(ctm.matrix));
		(void)k->fn_create_prop_blob(k->drm_fd, &ctm, sizeof(ctm),
			&new_ctm_blob);
	}

	/* 3. Build HDR_OUTPUT_METADATA blob if connector supports it */
	uint32_t new_hdr_blob = 0;
	if (o->prop_conn_hdr_metadata != 0 && o->hdr_meta.enabled != 0) {
		struct kms_drm_hdr_output_metadata hmeta;
		memset(&hmeta, 0, sizeof(hmeta));
		hmeta.metadata_type = 0; /* HDMI_STATIC_METADATA_TYPE1 */
		hmeta.hdmi_metadata_type1.eotf = (uint8_t)o->hdr_meta.eotf;
		hmeta.hdmi_metadata_type1.metadata_type = 0;
		for (int p = 0; p < 3; p++) {
			hmeta.hdmi_metadata_type1.display_primaries[p].x =
				o->hdr_meta.display_primaries_x[p];
			hmeta.hdmi_metadata_type1.display_primaries[p].y =
				o->hdr_meta.display_primaries_y[p];
		}
		hmeta.hdmi_metadata_type1.white_point.x = o->hdr_meta.white_point_x;
		hmeta.hdmi_metadata_type1.white_point.y = o->hdr_meta.white_point_y;
		hmeta.hdmi_metadata_type1.max_display_mastering_luminance =
			o->hdr_meta.max_display_mastering_luminance;
		hmeta.hdmi_metadata_type1.min_display_mastering_luminance =
			o->hdr_meta.min_display_mastering_luminance;
		hmeta.hdmi_metadata_type1.max_cll = o->hdr_meta.max_cll;
		hmeta.hdmi_metadata_type1.max_fall = o->hdr_meta.max_fall;
		(void)k->fn_create_prop_blob(k->drm_fd, &hmeta, sizeof(hmeta),
			&new_hdr_blob);
	}

	uint32_t old_gamma = o->drm_gamma_blob_id;
	uint32_t old_ctm = o->drm_ctm_blob_id;
	uint32_t old_hdr = o->drm_hdr_blob_id;
	o->drm_gamma_blob_id = new_gamma_blob;
	o->drm_ctm_blob_id = new_ctm_blob;
	o->drm_hdr_blob_id = new_hdr_blob;

	/* Commit immediately if CRTC is already active (zero latency Night Shift!) */
	if (o->drm_atomic_modeset_done && !k->suspended) {
		if (o->drm_flip_pending)
			kms_drain_drm_events_for(k, 25, o);
		void *areq = k->fn_atomic_alloc();
		if (areq != NULL) {
			int add_err = 0;
			if (o->prop_crtc_gamma_lut != 0) {
				add_err |= (k->fn_atomic_add_prop(areq, o->drm_crtc_id,
					o->prop_crtc_gamma_lut, o->drm_gamma_blob_id) < 0);
			}
			if (o->prop_crtc_ctm != 0) {
				add_err |= (k->fn_atomic_add_prop(areq, o->drm_crtc_id,
					o->prop_crtc_ctm, o->drm_ctm_blob_id) < 0);
			}
			if (o->prop_conn_hdr_metadata != 0) {
				add_err |= (k->fn_atomic_add_prop(areq, o->drm_connector_id,
					o->prop_conn_hdr_metadata, o->drm_hdr_blob_id) < 0);
			}
			if (add_err == 0) {
				int rc = k->fn_atomic_commit(k->drm_fd, areq,
					KMS_DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
				if (rc != 0) {
					fprintf(stderr, "venus_guestd: color atomic commit out[%u] failed (rc=%d errno=%d)\n",
						o->output_id, rc, errno);
				}
			}
			k->fn_atomic_free(areq);
		}
	}

	if (old_gamma != 0 && old_gamma != o->drm_gamma_blob_id)
		(void)k->fn_destroy_prop_blob(k->drm_fd, old_gamma);
	if (old_ctm != 0 && old_ctm != o->drm_ctm_blob_id)
		(void)k->fn_destroy_prop_blob(k->drm_fd, old_ctm);
	if (old_hdr != 0 && old_hdr != o->drm_hdr_blob_id)
		(void)k->fn_destroy_prop_blob(k->drm_fd, old_hdr);
}

static void
guestd_handle_kms_set_color(struct guestd_state *g, const struct venus_msg_header *req,
	const uint8_t *payload)
{
	if (g->kms == NULL)
		guestd_kms_init(g);
	if (g->kms == NULL || req->payload_size < sizeof(struct venus_cmd_kms_set_color)) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	guestd_kms_worker_wait_idle(g);

	struct venus_cmd_kms_set_color cmd;
	memcpy(&cmd, payload, sizeof(cmd));

	struct kms_state *k = g->kms;
	if (cmd.output_id >= k->cfg.output_count ||
	    cmd.output_id >= VENUS_KMS_MAX_OUTPUTS ||
	    !k->outputs[cmd.output_id].active ||
	    (cmd.flags & ~VENUS_KMS_COLOR_VALID_FLAGS) != 0) {
		send_generic_reply(g, req, VENUS_ERR_INVALID);
		return;
	}
	if ((cmd.flags & VENUS_KMS_COLOR_SET_GAMMA) != 0) {
		if ((cmd.color_temp_k != 0 && (cmd.color_temp_k < 1000U || cmd.color_temp_k > 10000U)) ||
		    (cmd.gamma_x1000 != 0 && (cmd.gamma_x1000 < 500U || cmd.gamma_x1000 > 3000U)) ||
		    (cmd.lut_count != 0 && cmd.lut_count != VENUS_KMS_GAMMA_LUT_ENTRIES)) {
			send_generic_reply(g, req, VENUS_ERR_INVALID);
			return;
		}
	}
	if ((cmd.flags & VENUS_KMS_COLOR_SET_HDR) != 0) {
		if (cmd.hdr.enabled > 1U || cmd.hdr.eotf > VENUS_HDR_EOTF_BT2100_HLG) {
			send_generic_reply(g, req, VENUS_ERR_INVALID);
			return;
		}
	}

	struct kms_output *o = &k->outputs[cmd.output_id];
	if ((cmd.flags & VENUS_KMS_COLOR_RESET) != 0) {
		o->color_temp_k = 6500U;
		o->gamma_x1000 = 1000U;
		o->has_custom_lut = false;
		o->has_ctm = false;
		memset(o->color_ctm, 0, sizeof(o->color_ctm));
		memset(&o->hdr_meta, 0, sizeof(o->hdr_meta));
		if (o->want_10bit) {
			o->want_10bit = false;
			if (o->dmabuf_active && o->dmabuf_10bit) {
				kms_destroy_output_dmabuf(g, k, o);
				o->dmabuf_failed = false;
				o->drm_atomic_modeset_done = false;
			}
		}
	}
	if ((cmd.flags & VENUS_KMS_COLOR_SET_GAMMA) != 0) {
		if (cmd.color_temp_k != 0)
			o->color_temp_k = cmd.color_temp_k;
		if (cmd.gamma_x1000 != 0)
			o->gamma_x1000 = cmd.gamma_x1000;
		if (cmd.lut_count == VENUS_KMS_GAMMA_LUT_ENTRIES) {
			memcpy(o->custom_lut, cmd.lut, sizeof(o->custom_lut));
			o->has_custom_lut = true;
		} else {
			o->has_custom_lut = false;
		}
	}
	if ((cmd.flags & VENUS_KMS_COLOR_SET_CTM) != 0) {
		memcpy(o->color_ctm, cmd.ctm, sizeof(o->color_ctm));
		o->has_ctm = true;
	}
	if ((cmd.flags & VENUS_KMS_COLOR_SET_HDR) != 0) {
		o->hdr_meta = cmd.hdr;
	}
	if ((cmd.flags & VENUS_KMS_COLOR_SET_10BIT) != 0) {
		bool want10 = (cmd.enable_10bit != 0) &&
			((k->cfg.outputs[cmd.output_id].flags & VENUS_KMS_OUT_10BIT_SCANOUT) != 0);
		if (want10 != o->want_10bit) {
			o->want_10bit = want10;
			if (o->dmabuf_active && o->dmabuf_10bit != want10) {
				kms_destroy_output_dmabuf(g, k, o);
				o->dmabuf_failed = false;
				o->drm_atomic_modeset_done = false;
			}
		}
	}

	kms_apply_output_color(k, o);

	/* Mirror Night Shift / gamma / CTM to auto-mirrored secondary outputs */
	if (cmd.output_id == 0) {
		for (uint32_t j = 1; j < k->cfg.output_count && j < VENUS_KMS_MAX_OUTPUTS; j++) {
			struct kms_output *mo = &k->outputs[j];
			if (!mo->active || !mo->connected || mo->has_independent_client)
				continue;
			mo->color_temp_k = o->color_temp_k;
			mo->gamma_x1000 = o->gamma_x1000;
			mo->has_custom_lut = o->has_custom_lut;
			if (mo->has_custom_lut)
				memcpy(mo->custom_lut, o->custom_lut, sizeof(mo->custom_lut));
			mo->has_ctm = o->has_ctm;
			if (mo->has_ctm)
				memcpy(mo->color_ctm, o->color_ctm, sizeof(mo->color_ctm));
			kms_apply_output_color(k, mo);
		}
	}

	fprintf(stderr, "venus_guestd: color out[%u] temp=%uK gamma=%.2f custom_lut=%d ctm=%d hdr=%u 10bit=%d\n",
		cmd.output_id, o->color_temp_k, (double)o->gamma_x1000 / 1000.0,
		o->has_custom_lut ? 1 : 0, o->has_ctm ? 1 : 0,
		o->hdr_meta.enabled, o->want_10bit ? 1 : 0);
	send_generic_reply(g, req, VENUS_OK);
}

#endif /* _VENUS_GUESTD_KMS_H_ */
