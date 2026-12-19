/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Mesa Venus (virtio-vulkan) / Zink (OpenGL 4.6-on-Vulkan) Winsys Bridge.
 *
 * This header provides a zero-dependency inline adapter mapping RenkuOS's
 * libvenus_transport.so BAR2 shared-memory client API directly onto the
 * renderer operations required by upstream Mesa's `src/virtio/vulkan/vn_renderer*`
 * backend (shmem allocation, host-visible BO creation, Venus capset query,
 * command stream submission, and timeline fence wait).
 *
 * Typical RenkuOS Mesa/Zink stack:
 *   OpenGL 4.6 app / BGLView
 *     -> Mesa Zink (MESA_LOADER_DRIVER_OVERRIDE=zink)
 *     -> Vulkan Loader (VK_ICD_FILENAMES=.../renku_venus_icd.json or Mesa Venus ICD)
 *     -> renku_vn_winsys_* (this header) / libvenus_transport.so
 *     -> NVMM BAR2 SHM -> Linux GPU MicroVM (venus_guestd + virglrenderer / ANV / RADV / NVK)
 */

#ifndef _RENKU_VENUS_MESA_WINSYS_H_
#define _RENKU_VENUS_MESA_WINSYS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "venus_client.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RENKU_VN_WINSYS_ABI_VERSION 1U

/* Matches virglrenderer VIRGL_RENDERER_CAPSET_VENUS = 4 */
#define RENKU_VN_CAPSET_ID_VENUS VENUS_CAPSET_ID_VENUS

struct renku_vn_winsys {
	uint32_t abi_version;
	struct venus_client *client;
	uint32_t ctx_id;
	uint32_t server_features;
	char backend_name[32];
	char vulkan_device_name[128];
};

struct renku_vn_shmem {
	struct venus_blob blob;
	uint32_t res_id;
	size_t mmap_size;
	void *mmap_ptr;
};

struct renku_vn_bo {
	struct venus_blob blob;
	uint32_t res_id;
	size_t size;
	uint32_t blob_flags;
	void *mmap_ptr;
};

static inline int
renku_vn_winsys_open(const char *socket_path, const char *app_name,
	struct renku_vn_winsys **out_ws)
{
	if (out_ws == NULL)
		return VENUS_ERR_INVALID;
	*out_ws = NULL;

	struct renku_vn_winsys *ws = (struct renku_vn_winsys *)calloc(1, sizeof(*ws));
	if (ws == NULL)
		return VENUS_ERR_NOMEM;

	ws->abi_version = RENKU_VN_WINSYS_ABI_VERSION;
	const char *path = socket_path;
	if (path == NULL || path[0] == '\0')
		path = getenv("RENKU_VENUS_SOCKET");
	if (path == NULL || path[0] == '\0')
		path = VENUS_CTRL_DEFAULT_SOCKET;

	int rc = venus_client_connect(path,
		app_name != NULL ? app_name : "mesa-venus-zink", &ws->client);
	if (rc != 0) {
		free(ws);
		return rc;
	}

	const struct venus_rsp_hello *info = venus_client_info(ws->client);
	uint32_t ctx_flags = 0;
	if (info != NULL && (info->server_features & VENUS_FEAT_VIRGL_VENUS) != 0)
		ctx_flags |= VENUS_CTX_FLAG_VIRGL_VENUS;

	rc = venus_client_ctx_create_ex(ws->client, RENKU_VN_CAPSET_ID_VENUS,
		ctx_flags, app_name != NULL ? app_name : "mesa-venus", &ws->ctx_id);
	if (rc != 0) {
		venus_client_disconnect(ws->client);
		free(ws);
		return rc;
	}

	if (info != NULL) {
		ws->server_features = info->server_features;
		memcpy(ws->backend_name, info->backend_name,
			sizeof(ws->backend_name) - 1);
		memcpy(ws->vulkan_device_name, info->device_name,
			sizeof(ws->vulkan_device_name) - 1);
	}

	*out_ws = ws;
	return 0;
}

static inline void
renku_vn_winsys_close(struct renku_vn_winsys *ws)
{
	if (ws == NULL)
		return;
	if (ws->client != NULL) {
		if (ws->ctx_id != 0)
			(void)venus_client_ctx_destroy(ws->client, ws->ctx_id);
		venus_client_disconnect(ws->client);
	}
	free(ws);
}

static inline int
renku_vn_winsys_get_capset(struct renku_vn_winsys *ws, uint32_t capset_version,
	void *out_data, size_t max_size, size_t *out_size)
{
	if (ws == NULL || ws->client == NULL || out_data == NULL || max_size == 0)
		return VENUS_ERR_INVALID;

	struct venus_rsp_get_capset rsp;
	memset(&rsp, 0, sizeof(rsp));
	int rc = venus_client_get_capset(ws->client, RENKU_VN_CAPSET_ID_VENUS,
		capset_version, &rsp);
	if (rc != 0)
		return rc;

	size_t n = rsp.data_size;
	if (n > sizeof(rsp.data))
		n = sizeof(rsp.data);
	if (n > max_size)
		n = max_size;
	memcpy(out_data, rsp.data, n);
	if (out_size != NULL)
		*out_size = n;
	return 0;
}

/*
 * Allocate a zero-copy BAR2 shared-memory object for Mesa Venus's
 * vn_renderer_shmem (command stream ring, reply shmem, or feedback buffer).
 */
static inline int
renku_vn_winsys_shmem_create(struct renku_vn_winsys *ws, size_t size,
	struct renku_vn_shmem *out_shmem)
{
	if (ws == NULL || ws->client == NULL || out_shmem == NULL || size == 0)
		return VENUS_ERR_INVALID;

	memset(out_shmem, 0, sizeof(*out_shmem));
	int rc = venus_client_blob_create(ws->client, ws->ctx_id,
		VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE | VENUS_BLOB_FLAG_SHAREABLE,
		0, (uint64_t)size, &out_shmem->blob);
	if (rc != 0)
		return rc;

	out_shmem->res_id = out_shmem->blob.resource_id;
	out_shmem->mmap_size = (size_t)out_shmem->blob.size;
	out_shmem->mmap_ptr = out_shmem->blob.host_ptr;
	return 0;
}

static inline void
renku_vn_winsys_shmem_destroy(struct renku_vn_winsys *ws,
	struct renku_vn_shmem *shmem)
{
	if (ws == NULL || ws->client == NULL || shmem == NULL)
		return;
	if (shmem->res_id != 0)
		(void)venus_client_blob_destroy(ws->client, ws->ctx_id, &shmem->blob);
	memset(shmem, 0, sizeof(*shmem));
}

/*
 * Create a zero-copy host-visible buffer object (vn_renderer_bo) backed by
 * RenkuOS BAR2 SHM. When VENUS_FEAT_EXT_MEM_HOST is advertised by the guest
 * daemon, the physical GPU can import this memory via VK_EXT_external_memory_host
 * for zero-copy DMA uploads.
 */
static inline int
renku_vn_winsys_bo_create(struct renku_vn_winsys *ws, uint64_t blob_id,
	size_t size, uint32_t blob_flags, struct renku_vn_bo *out_bo)
{
	if (ws == NULL || ws->client == NULL || out_bo == NULL || size == 0)
		return VENUS_ERR_INVALID;

	memset(out_bo, 0, sizeof(*out_bo));
	uint32_t blob_mem = (blob_id == 0)
		? VENUS_BLOB_MEM_GUEST : VENUS_BLOB_MEM_HOST3D;
	uint32_t create_flags = blob_flags;
	if (blob_mem == VENUS_BLOB_MEM_HOST3D)
		create_flags |= VENUS_BLOB_FLAG_HOST_SHADOW;
	int rc = venus_client_blob_create(ws->client, ws->ctx_id,
		blob_mem, create_flags, blob_id, (uint64_t)size, &out_bo->blob);
	if (rc != 0)
		return rc;

	out_bo->res_id = out_bo->blob.resource_id;
	out_bo->size = (size_t)out_bo->blob.size;
	out_bo->blob_flags = blob_flags;
	out_bo->mmap_ptr = out_bo->blob.host_ptr;
	return 0;
}

static inline void
renku_vn_winsys_bo_destroy(struct renku_vn_winsys *ws, struct renku_vn_bo *bo)
{
	if (ws == NULL || ws->client == NULL || bo == NULL)
		return;
	if (bo->res_id != 0)
		(void)venus_client_blob_destroy(ws->client, ws->ctx_id, &bo->blob);
	memset(bo, 0, sizeof(*bo));
}

/*
 * Submit a Venus CS command buffer from a shmem object (zero-copy) or inline
 * buffer, optionally returning a monotonic timeline fence ID.
 */
static inline int
renku_vn_winsys_submit(struct renku_vn_winsys *ws,
	const struct renku_vn_shmem *cs_shmem, uint64_t cs_offset,
	const void *inline_data, uint32_t cs_size, uint32_t ring_idx,
	bool wait_reply, uint64_t *out_fence_id)
{
	if (ws == NULL || ws->client == NULL)
		return VENUS_ERR_INVALID;
	return venus_client_submit_cs(ws->client, ws->ctx_id,
		cs_shmem != NULL ? &cs_shmem->blob : NULL,
		cs_offset, inline_data, cs_size, ring_idx, wait_reply, out_fence_id);
}

static inline int
renku_vn_winsys_wait_fence(struct renku_vn_winsys *ws, uint64_t fence_id,
	uint32_t timeout_ms)
{
	if (ws == NULL || ws->client == NULL)
		return VENUS_ERR_INVALID;
	return venus_client_wait_fence(ws->client, fence_id, timeout_ms);
}

static inline int
renku_vn_winsys_bo_sync(struct renku_vn_winsys *ws,
	const struct renku_vn_bo *bo, uint32_t direction,
	uint64_t offset, uint64_t size)
{
	if (ws == NULL || ws->client == NULL || bo == NULL)
		return VENUS_ERR_INVALID;
	return venus_client_blob_sync(ws->client, ws->ctx_id, &bo->blob,
		direction, offset, size);
}

static inline int
renku_vn_winsys_bo_sync_dirty(struct renku_vn_winsys *ws,
	const struct renku_vn_bo *bo, uint32_t direction,
	uint64_t offset, uint64_t size,
	uint64_t *dirty_start_out, uint64_t *dirty_end_out)
{
	if (ws == NULL || ws->client == NULL || bo == NULL)
		return VENUS_ERR_INVALID;
	return venus_client_blob_sync_range(ws->client, ws->ctx_id, &bo->blob,
		direction, offset, size, dirty_start_out, dirty_end_out);
}

static inline int
renku_vn_winsys_bo_get_map_info(struct renku_vn_winsys *ws,
	const struct renku_vn_bo *bo, struct venus_rsp_blob_map_info *out_info)
{
	if (ws == NULL || ws->client == NULL || bo == NULL || out_info == NULL)
		return VENUS_ERR_INVALID;
	return venus_client_blob_get_map_info(ws->client, ws->ctx_id,
		bo->res_id, out_info);
}

static inline int
renku_vn_winsys_bo_export_scanout(struct renku_vn_winsys *ws,
	const struct renku_vn_bo *bo, uint32_t width, uint32_t height,
	uint32_t stride, uint32_t drm_format,
	struct venus_rsp_blob_export_scanout *out_rsp)
{
	if (ws == NULL || ws->client == NULL || bo == NULL || out_rsp == NULL)
		return VENUS_ERR_INVALID;
	struct venus_cmd_blob_export_scanout cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.resource_id = bo->res_id;
	cmd.width = width;
	cmd.height = height;
	cmd.stride = stride;
	cmd.drm_format = drm_format;
	return venus_client_blob_export_scanout(ws->client, ws->ctx_id, &cmd, out_rsp);
}

static inline bool
renku_vn_winsys_has_virgl_venus(const struct renku_vn_winsys *ws)
{
	return ws != NULL && (ws->server_features & VENUS_FEAT_VIRGL_VENUS) != 0;
}

static inline bool
renku_vn_winsys_has_video_decode(const struct renku_vn_winsys *ws)
{
	return ws != NULL && (ws->server_features & VENUS_FEAT_VIDEO_DECODE) != 0;
}

static inline bool
renku_vn_winsys_has_hw_gpu(const struct renku_vn_winsys *ws)
{
	return ws != NULL && (ws->server_features & VENUS_FEAT_HW_GPU) != 0;
}

static inline bool
renku_vn_winsys_has_ext_mem_host(const struct renku_vn_winsys *ws)
{
	return ws != NULL && (ws->server_features & VENUS_FEAT_EXT_MEM_HOST) != 0;
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_MESA_WINSYS_H_ */
