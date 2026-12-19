/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 * All rights reserved.
 *
 * On-Screen KDL Live Linear Scanout Aperture descriptor & pure validation
 * helpers shared across venus_guestd, gpu_microvm, nvmm, and unit tests.
 */
#ifndef _RENKU_VENUS_KDL_SCANOUT_H_
#define _RENKU_VENUS_KDL_SCANOUT_H_

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VENUS_KDL_MAX_WIDTH		16384U
#define VENUS_KDL_MAX_HEIGHT		16384U
#define VENUS_KDL_MIN_DIM		64U
#define VENUS_KDL_MAX_STRIDE		65536U
#define VENUS_KDL_MAX_FB_BYTES		(256ULL * 1024ULL * 1024ULL)

/* Intel IGD Display Plane register offsets relative to BAR0 + 0x70000 */
#define VENUS_IGD_DISP_PIPE_COUNT	3U
#define VENUS_IGD_DISP_PIPE_STRIDE	0x1000U
#define VENUS_IGD_DISP_PLANE_CTL	0x180U
#define VENUS_IGD_DISP_PLANE_STRIDE	0x188U
#define VENUS_IGD_DISP_PLANE_SURF	0x19cU
#define VENUS_IGD_DISP_PLANE_ENABLE	(1U << 31)
/* Gen4-8 bit 10 = X-tiled; Gen9+ bits 12:10 = tiling mode (000 = linear) */
#define VENUS_IGD_DISP_TILING_MASK	0x1c00U
#define VENUS_IGD_DISP_SURF_ADDR_MASK	0xfffff000U

struct venus_kdl_scanout_snapshot {
	uint32_t valid;
	uint32_t bar_index;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t depth;
	uint64_t bar_offset;
};


/*
 * Validate KDL framebuffer geometry and PCI BAR aperture bounds strictly.
 * Returns true and outputs page-aligned mapping size in *out_map_size if safe.
 */
static inline bool
venus_kdl_validate_bar_fb(uint32_t bar_index, uint64_t bar_hpa,
	uint64_t bar_size, bool bar_is_io, uint64_t bar_offset,
	uint32_t width, uint32_t height, uint32_t stride, uint32_t depth,
	uint64_t page_size, uint64_t *out_map_size)
{
	if (bar_index >= 6U || bar_is_io || bar_hpa == 0 || bar_size == 0)
		return false;
	if (page_size == 0 || (page_size & (page_size - 1ULL)) != 0)
		return false;
	if ((bar_hpa & (page_size - 1ULL)) != 0)
		return false;
	if ((bar_offset & (page_size - 1ULL)) != 0)
		return false;
	if (width < VENUS_KDL_MIN_DIM || width > VENUS_KDL_MAX_WIDTH)
		return false;
	if (height < VENUS_KDL_MIN_DIM || height > VENUS_KDL_MAX_HEIGHT)
		return false;
	if (depth != 16U && depth != 24U && depth != 30U && depth != 32U)
		return false;

	uint32_t bpp = (depth + 7U) / 8U;
	uint64_t min_stride = (uint64_t)width * (uint64_t)bpp;
	if ((uint64_t)stride < min_stride || stride > VENUS_KDL_MAX_STRIDE)
		return false;

	uint64_t raw_bytes = (uint64_t)stride * (uint64_t)height;
	if (raw_bytes == 0 || raw_bytes > VENUS_KDL_MAX_FB_BYTES)
		return false;
	if (raw_bytes > UINT64_MAX - (page_size - 1ULL))
		return false;
	uint64_t map_size = (raw_bytes + (page_size - 1ULL)) & ~(page_size - 1ULL);
	if (map_size == 0 || map_size > VENUS_KDL_MAX_FB_BYTES)
		return false;

	if (bar_offset > bar_size || map_size > bar_size - bar_offset)
		return false;
	if (bar_hpa > UINT64_MAX - bar_offset)
		return false;
	if (bar_hpa + bar_offset > UINT64_MAX - map_size)
		return false;

	if (out_map_size != NULL)
		*out_map_size = map_size;
	return true;
}


/*
 * Inspect Intel IGD display plane registers (mapped at BAR0 + 0x70000, 16 KiB)
 * to locate the active linear primary plane matching expected_stride & height
 * within the CPU-mappable GMADR BAR2 aperture.
 */
static inline bool
venus_kdl_igd_probe_linear_plane(const volatile uint32_t *disp_mmio,
	uint32_t expected_stride, uint32_t expected_height,
	uint64_t gmadr_bar_size, uint64_t *out_bar_offset)
{
	if (disp_mmio == NULL || expected_stride == 0 || expected_height == 0
		|| gmadr_bar_size == 0) {
		return false;
	}
	uint64_t fb_bytes = (uint64_t)expected_stride * (uint64_t)expected_height;
	if (fb_bytes == 0 || fb_bytes > gmadr_bar_size)
		return false;

	for (uint32_t pipe = 0; pipe < VENUS_IGD_DISP_PIPE_COUNT; pipe++) {
		const volatile uint32_t *reg = disp_mmio
			+ (pipe * VENUS_IGD_DISP_PIPE_STRIDE) / 4U;
		uint32_t ctl = reg[VENUS_IGD_DISP_PLANE_CTL / 4U];
		if (ctl == UINT32_MAX || (ctl & VENUS_IGD_DISP_PLANE_ENABLE) == 0)
			continue;
		/* Must be strictly linear (DRM_FORMAT_MOD_LINEAR). */
		if ((ctl & VENUS_IGD_DISP_TILING_MASK) != 0)
			continue;

		uint32_t pstride = reg[VENUS_IGD_DISP_PLANE_STRIDE / 4U];
		/* Gen4-8 DSPSTRIDE is in bytes; Gen9+ PLANE_STRIDE is in 64-byte blocks. */
		bool stride_ok = (pstride == expected_stride)
			|| ((uint64_t)pstride * 64ULL == (uint64_t)expected_stride);
		if (!stride_ok)
			continue;

		uint32_t surf_raw = reg[VENUS_IGD_DISP_PLANE_SURF / 4U];
		if (surf_raw == UINT32_MAX)
			continue;
		uint64_t surf_off = (uint64_t)(surf_raw & VENUS_IGD_DISP_SURF_ADDR_MASK);
		if (surf_off <= gmadr_bar_size && fb_bytes <= gmadr_bar_size - surf_off) {
			if (out_bar_offset != NULL)
				*out_bar_offset = surf_off;
			return true;
		}
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_KDL_SCANOUT_H_ */
