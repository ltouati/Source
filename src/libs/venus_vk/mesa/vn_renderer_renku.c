/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Mesa Venus (src/virtio/vulkan) renderer backend for RenkuOS Reverse Venus.
 *
 * Bridges upstream Mesa's Venus Vulkan ICD directly onto RenkuOS's
 * libvenus_transport.so BAR4 isolated shared-memory transport (zero-copy
 * shmem rings/replies/feedback + dirty-page coherent HOST3D BO sync +
 * timeline fence waits) without requiring Linux libdrm or virtio-gpu.
 */

#include "vn_renderer_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "util/list.h"
#include "util/os_misc.h"
#include "util/u_process.h"
#include "virtio/virtio-gpu/venus_hw.h"

#include <graphics/venus/venus_mesa_winsys.h>

#define RENKU_PCI_VENDOR_ID		0x1B36U
#define RENKU_PCI_DEVICE_ID		0x5645U
#define RENKU_MAX_TIMELINE_COUNT	64U
#define RENKU_DEFAULT_TIMEOUT_MS	30000U
#define RENKU_PAGE_SIZE			4096U
#define RENKU_MAX_INLINE_CS \
	(VENUS_MAX_MSG_PAYLOAD - sizeof(struct venus_cmd_submit_cs))

struct renku_renderer;

struct renku_shmem {
	struct vn_renderer_shmem base;
	struct renku_vn_shmem rshmem;
};

struct renku_bo {
	struct vn_renderer_bo base;
	struct renku_vn_bo rbo;
	uint32_t blob_flags;
	VkMemoryPropertyFlags mem_flags;
	bool mapped;
	bool explicit_coherency;
	uint64_t flush_lo;
	uint64_t flush_hi;
	uint8_t *shadow;
	struct list_head mapped_head;
};

struct renku_sync {
	struct vn_renderer_sync base;
	uint64_t value;
	uint64_t pending_fence;
	uint64_t pending_value;
};

struct renku_renderer {
	struct vn_renderer base;
	struct vn_instance *instance;

	mtx_t lock;
	struct renku_vn_winsys *ws;
	struct virgl_renderer_capset_venus capset;
	struct vn_renderer_shmem_cache shmem_cache;

	struct list_head mapped_bos;
	uint64_t gpu_submit_seq;
	uint64_t gpu_synced_seq;

	/* Reusable scratch shmem for oversized (> inline) submit_cs batches */
	struct renku_vn_shmem scratch_cs;
	bool has_scratch_cs;
};

static inline uint32_t
renku_virgl_res_id(const struct renku_renderer *renku, uint32_t local_res_id)
{
	uint32_t ch = venus_client_channel_id(renku->ws->client) & 0xFFU;
	return (ch << 24) | (local_res_id & 0x00FFFFFFU);
}

static uint32_t
renku_timeout_ns_to_ms(uint64_t timeout_ns)
{
	if (timeout_ns == 0)
		return 1; /* Avoid venus_client_wait_fence(0) -> 10s default */
	if (timeout_ns == UINT64_MAX)
		return RENKU_DEFAULT_TIMEOUT_MS;
	uint64_t ms = (timeout_ns + 999999ULL) / 1000000ULL;
	if (ms == 0)
		ms = 1;
	if (ms > UINT32_MAX)
		ms = UINT32_MAX;
	return (uint32_t)ms;
}

static void
renku_sync_bo_to_device_dirty_locked(struct renku_renderer *renku,
	struct renku_bo *bo)
{
	const size_t total = bo->base.mmap_size;
	const uint8_t *src = (const uint8_t *)bo->base.mmap_ptr;
	if (total == 0 || src == NULL)
		return;

	if (bo->shadow == NULL) {
		(void)renku_vn_winsys_bo_sync(renku->ws, &bo->rbo,
			VENUS_BLOB_SYNC_TO_DEVICE, 0, total);
		return;
	}

	size_t off = 0;
	while (off < total) {
		size_t chunk = total - off;
		if (chunk > RENKU_PAGE_SIZE)
			chunk = RENKU_PAGE_SIZE;
		if (memcmp(src + off, bo->shadow + off, chunk) == 0) {
			off += chunk;
			continue;
		}
		size_t run_start = off;
		size_t run_end = off + chunk;
		size_t clean_gap = 0;
		off += chunk;
		while (off < total) {
			size_t c2 = total - off;
			if (c2 > RENKU_PAGE_SIZE)
				c2 = RENKU_PAGE_SIZE;
			if (memcmp(src + off, bo->shadow + off, c2) == 0) {
				clean_gap += c2;
				off += c2;
				if (clean_gap >= 4U * RENKU_PAGE_SIZE)
					break;
				continue;
			}
			clean_gap = 0;
			off += c2;
			run_end = off;
		}
		size_t run_len = run_end - run_start;
		if (renku_vn_winsys_bo_sync(renku->ws, &bo->rbo,
				VENUS_BLOB_SYNC_TO_DEVICE, run_start, run_len) == 0) {
			memcpy(bo->shadow + run_start, src + run_start, run_len);
		}
	}
}

static void
renku_sync_mapped_bos_locked(struct renku_renderer *renku, bool to_device)
{
	if (to_device) {
		renku->gpu_submit_seq++;
		list_for_each_entry(struct renku_bo, bo, &renku->mapped_bos,
				mapped_head) {
			if (bo->explicit_coherency) {
				if (bo->flush_hi > bo->flush_lo) {
					uint64_t fl = bo->flush_lo;
					uint64_t len = bo->flush_hi - fl;
					bo->flush_lo = 0;
					bo->flush_hi = 0;
					(void)renku_vn_winsys_bo_sync(renku->ws, &bo->rbo,
						VENUS_BLOB_SYNC_TO_DEVICE, fl, len);
				}
			} else {
				renku_sync_bo_to_device_dirty_locked(renku, bo);
			}
		}
	} else {
		list_for_each_entry(struct renku_bo, bo, &renku->mapped_bos,
				mapped_head) {
			if (bo->explicit_coherency)
				continue;
			if (bo->base.mmap_size > 0 && bo->base.mmap_ptr != NULL) {
				uint64_t dstart = 0;
				uint64_t dend = bo->base.mmap_size;
				if (renku_vn_winsys_bo_sync_dirty(renku->ws, &bo->rbo,
						VENUS_BLOB_SYNC_FROM_DEVICE, 0,
						bo->base.mmap_size, &dstart, &dend) == 0 &&
				    bo->shadow != NULL && dend > dstart &&
				    dend <= bo->base.mmap_size) {
					memcpy(bo->shadow + dstart,
						(const uint8_t *)bo->base.mmap_ptr + dstart,
						(size_t)(dend - dstart));
				}
			}
		}
		renku->gpu_synced_seq = renku->gpu_submit_seq;
	}
}

void
vn_renderer_renku_sync_mapped_bos(struct vn_renderer *renderer, bool to_device)
{
	if (renderer == NULL)
		return;
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	mtx_lock(&renku->lock);
	renku_sync_mapped_bos_locked(renku, to_device);
	mtx_unlock(&renku->lock);
}

static VkResult
renku_submit_batch_locked(struct renku_renderer *renku,
	const struct vn_renderer_submit_batch *batch)
{
	if (batch == NULL)
		return VK_SUCCESS;

	/*
	 * Do NOT sync mapped BOs TO_DEVICE here: ring_idx==0 protocol notifies
	 * and vn_ring_submit_roundtrip() run *after* GPU work has already been
	 * submitted, so pushing host BO copies here would clobber GPU-written
	 * readback/staging buffers. Host->device coherency is flushed right
	 * before GPU execution in vn_QueueSubmit / vn_QueueSubmit2.
	 */
	const bool want_fence = (batch->sync_count > 0);
	const bool wait_reply = (!want_fence && batch->ring_idx == 0);
	uint64_t fence_id = 0;
	int rc = 0;

	if (batch->cs_size == 0) {
		if (want_fence) {
			rc = renku_vn_winsys_submit(renku->ws, NULL, 0, NULL, 0,
				batch->ring_idx, false, &fence_id);
		}
	} else if (batch->cs_data == NULL) {
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	} else if (batch->cs_size <= RENKU_MAX_INLINE_CS) {
		rc = renku_vn_winsys_submit(renku->ws, NULL, 0, batch->cs_data,
			(uint32_t)batch->cs_size, batch->ring_idx, wait_reply,
			want_fence ? &fence_id : NULL);
	} else {
		if (batch->cs_size > UINT32_MAX - RENKU_PAGE_SIZE)
			return VK_ERROR_OUT_OF_HOST_MEMORY;
		if (!renku->has_scratch_cs ||
		    renku->scratch_cs.mmap_size < batch->cs_size) {
			if (renku->has_scratch_cs) {
				renku_vn_winsys_shmem_destroy(renku->ws, &renku->scratch_cs);
				renku->has_scratch_cs = false;
			}
			size_t alloc_sz = (batch->cs_size + RENKU_PAGE_SIZE - 1U)
				& ~(size_t)(RENKU_PAGE_SIZE - 1U);
			if (renku_vn_winsys_shmem_create(renku->ws, alloc_sz,
					&renku->scratch_cs) != 0)
				return VK_ERROR_OUT_OF_HOST_MEMORY;
			renku->has_scratch_cs = true;
		}
		memcpy(renku->scratch_cs.mmap_ptr, batch->cs_data, batch->cs_size);
		rc = renku_vn_winsys_submit(renku->ws, &renku->scratch_cs, 0,
			NULL, (uint32_t)batch->cs_size, batch->ring_idx, wait_reply,
			want_fence ? &fence_id : NULL);
	}

	if (rc != 0)
		return VK_ERROR_DEVICE_LOST;

	for (uint32_t i = 0; i < batch->sync_count; i++) {
		struct renku_sync *sync = (struct renku_sync *)batch->syncs[i];
		const uint64_t val = batch->sync_values[i];
		if (sync == NULL)
			continue;
		if (fence_id != 0) {
			sync->pending_fence = fence_id;
			if (val > sync->pending_value)
				sync->pending_value = val;
		} else {
			if (val > sync->value)
				sync->value = val;
		}
	}

	return VK_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* Sync Operations                                                            */
/* -------------------------------------------------------------------------- */

static VkResult
renku_sync_create(struct vn_renderer *renderer, uint64_t initial_val,
	struct vn_renderer_sync **out_sync)
{
	(void)renderer;
	struct renku_sync *sync = calloc(1, sizeof(*sync));
	if (sync == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	sync->value = initial_val;
	*out_sync = &sync->base;
	return VK_SUCCESS;
}

static void
renku_sync_destroy(struct vn_renderer *renderer,
	struct vn_renderer_sync *sync)
{
	(void)renderer;
	free(sync);
}

static VkResult
renku_sync_reset(struct vn_renderer *renderer,
	struct vn_renderer_sync *_sync)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_sync *sync = (struct renku_sync *)_sync;
	mtx_lock(&renku->lock);
	sync->value = 0;
	sync->pending_fence = 0;
	sync->pending_value = 0;
	mtx_unlock(&renku->lock);
	return VK_SUCCESS;
}

static VkResult
renku_sync_read(struct vn_renderer *renderer,
	struct vn_renderer_sync *_sync, uint64_t *val)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_sync *sync = (struct renku_sync *)_sync;
	mtx_lock(&renku->lock);
	if (sync->pending_fence != 0) {
		int rc = renku_vn_winsys_wait_fence(renku->ws, sync->pending_fence, 1);
		if (rc == 0) {
			if (sync->pending_value > sync->value)
				sync->value = sync->pending_value;
			sync->pending_fence = 0;
		}
	}
	*val = sync->value;
	mtx_unlock(&renku->lock);
	return VK_SUCCESS;
}

static VkResult
renku_sync_write(struct vn_renderer *renderer,
	struct vn_renderer_sync *_sync, uint64_t val)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_sync *sync = (struct renku_sync *)_sync;
	mtx_lock(&renku->lock);
	if (val > sync->value)
		sync->value = val;
	if (sync->value >= sync->pending_value)
		sync->pending_fence = 0;
	mtx_unlock(&renku->lock);
	return VK_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* BO Operations                                                              */
/* -------------------------------------------------------------------------- */

static uint32_t
renku_bo_blob_flags(VkMemoryPropertyFlags flags,
	VkExternalMemoryHandleTypeFlags external_handles)
{
	uint32_t blob_flags = 0;
	if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
		blob_flags |= VENUS_BLOB_FLAG_MAPPABLE;
	if (external_handles != 0)
		blob_flags |= VENUS_BLOB_FLAG_SHAREABLE;
	return blob_flags;
}

static VkResult
renku_bo_create_from_device_memory(struct vn_renderer *renderer,
	struct vn_renderer_submit_batch *batch, VkDeviceSize size,
	vn_object_id mem_id, VkMemoryPropertyFlags flags,
	VkExternalMemoryHandleTypeFlags external_handles,
	struct vn_renderer_bo **out_bo)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	if (size == 0 || size > SIZE_MAX)
		return VK_ERROR_OUT_OF_DEVICE_MEMORY;

	struct renku_bo *bo = calloc(1, sizeof(*bo));
	if (bo == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;

	const uint32_t blob_flags = renku_bo_blob_flags(flags, external_handles);

	mtx_lock(&renku->lock);
	if (batch != NULL) {
		VkResult bres = renku_submit_batch_locked(renku, batch);
		if (bres != VK_SUCCESS) {
			mtx_unlock(&renku->lock);
			free(bo);
			return bres;
		}
	}

	int rc = renku_vn_winsys_bo_create(renku->ws, mem_id, (size_t)size,
		blob_flags, &bo->rbo);
	mtx_unlock(&renku->lock);

	if (rc != 0) {
		free(bo);
		return (rc == VENUS_ERR_NOSPC || rc == VENUS_ERR_NOMEM)
			? VK_ERROR_OUT_OF_DEVICE_MEMORY
			: VK_ERROR_INITIALIZATION_FAILED;
	}

	bo->base.refcount = VN_REFCOUNT_INIT(1);
	bo->base.res_id = renku_virgl_res_id(renku, bo->rbo.res_id);
	bo->base.mmap_size = (size_t)size;
	bo->base.mmap_ptr = NULL;
	bo->blob_flags = blob_flags;
	bo->mem_flags = flags;
	bo->mapped = false;
	bo->shadow = NULL;
	list_inithead(&bo->mapped_head);

	*out_bo = &bo->base;
	return VK_SUCCESS;
}

static bool
renku_bo_destroy(struct vn_renderer *renderer, struct vn_renderer_bo *_bo)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_bo *bo = (struct renku_bo *)_bo;

	mtx_lock(&renku->lock);
	if (bo->mapped) {
		list_del(&bo->mapped_head);
		bo->mapped = false;
	}
	free(bo->shadow);
	bo->shadow = NULL;
	renku_vn_winsys_bo_destroy(renku->ws, &bo->rbo);
	mtx_unlock(&renku->lock);

	free(bo);
	return true;
}

static int
renku_bo_export_dma_buf(struct vn_renderer *renderer,
	struct vn_renderer_bo *bo)
{
	(void)renderer;
	(void)bo;
	return -1;
}

int vn_renderer_renku_export_scanout_token(struct vn_renderer *renderer,
	struct vn_renderer_bo *_bo, uint32_t width, uint32_t height,
	uint32_t stride, uint32_t drm_format, uint32_t *out_token);

int
vn_renderer_renku_export_scanout_token(struct vn_renderer *renderer,
	struct vn_renderer_bo *_bo, uint32_t width, uint32_t height,
	uint32_t stride, uint32_t drm_format, uint32_t *out_token)
{
	if (renderer == NULL || _bo == NULL || out_token == NULL)
		return -1;
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_bo *bo = (struct renku_bo *)_bo;
	if ((bo->blob_flags & VENUS_BLOB_FLAG_SHAREABLE) == 0)
		return -1;

	struct venus_rsp_blob_export_scanout rsp;
	memset(&rsp, 0, sizeof(rsp));
	mtx_lock(&renku->lock);
	int rc = renku_vn_winsys_bo_export_scanout(renku->ws, &bo->rbo,
		width, height, stride, drm_format, &rsp);
	mtx_unlock(&renku->lock);
	if (rc != 0 || rsp.scanout_token == 0)
		return -1;

	*out_token = rsp.scanout_token;
	return 0;
}

static void *
renku_bo_map(struct vn_renderer *renderer, struct vn_renderer_bo *_bo,
	void *placed_addr)
{
	(void)placed_addr;
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_bo *bo = (struct renku_bo *)_bo;

	if ((bo->blob_flags & VENUS_BLOB_FLAG_MAPPABLE) == 0 ||
	    bo->rbo.mmap_ptr == NULL)
		return NULL;

	mtx_lock(&renku->lock);
	if (!bo->mapped) {
		bo->base.mmap_ptr = bo->rbo.mmap_ptr;
		bo->mapped = true;
		list_addtail(&bo->mapped_head, &renku->mapped_bos);
		if (bo->base.mmap_size > 0) {
			(void)renku_vn_winsys_bo_sync(renku->ws, &bo->rbo,
				VENUS_BLOB_SYNC_FROM_DEVICE, 0, bo->base.mmap_size);
			bo->shadow = malloc(bo->base.mmap_size);
			if (bo->shadow != NULL) {
				memcpy(bo->shadow, bo->base.mmap_ptr,
					bo->base.mmap_size);
			}
		}
	}
	mtx_unlock(&renku->lock);

	return bo->base.mmap_ptr;
}

static void
renku_bo_flush(struct vn_renderer *renderer, struct vn_renderer_bo *_bo,
	VkDeviceSize offset, VkDeviceSize size)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_bo *bo = (struct renku_bo *)_bo;
	if (bo == NULL || offset >= bo->base.mmap_size)
		return;
	if (size == VK_WHOLE_SIZE || size > bo->base.mmap_size - offset)
		size = bo->base.mmap_size - offset;
	if (size == 0)
		return;

	uint64_t lo = (uint64_t)offset;
	uint64_t hi = lo + (uint64_t)size;

	mtx_lock(&renku->lock);
	if (!bo->explicit_coherency) {
		bo->explicit_coherency = true;
		free(bo->shadow);
		bo->shadow = NULL;
	}
	if (bo->flush_hi == 0) {
		bo->flush_lo = lo;
		bo->flush_hi = hi;
	} else if ((lo <= bo->flush_hi || lo - bo->flush_hi <= 65536ULL) &&
	           (hi >= bo->flush_lo || bo->flush_lo - hi <= 65536ULL)) {
		if (lo < bo->flush_lo)
			bo->flush_lo = lo;
		if (hi > bo->flush_hi)
			bo->flush_hi = hi;
	} else {
		/* Disjoint range > 64 KiB apart: push prior range immediately. */
		(void)renku_vn_winsys_bo_sync(renku->ws, &bo->rbo,
			VENUS_BLOB_SYNC_TO_DEVICE, bo->flush_lo,
			bo->flush_hi - bo->flush_lo);
		bo->flush_lo = lo;
		bo->flush_hi = hi;
	}
	mtx_unlock(&renku->lock);
}

static void
renku_bo_invalidate(struct vn_renderer *renderer, struct vn_renderer_bo *_bo,
	VkDeviceSize offset, VkDeviceSize size)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_bo *bo = (struct renku_bo *)_bo;
	if (bo == NULL || offset >= bo->base.mmap_size)
		return;
	if (size == VK_WHOLE_SIZE || size > bo->base.mmap_size - offset)
		size = bo->base.mmap_size - offset;
	if (size == 0)
		return;

	mtx_lock(&renku->lock);
	if (!bo->explicit_coherency) {
		bo->explicit_coherency = true;
		free(bo->shadow);
		bo->shadow = NULL;
	}
	if (bo->flush_hi > bo->flush_lo) {
		uint64_t fl = bo->flush_lo;
		uint64_t len = bo->flush_hi - fl;
		bo->flush_lo = 0;
		bo->flush_hi = 0;
		(void)renku_vn_winsys_bo_sync(renku->ws, &bo->rbo,
			VENUS_BLOB_SYNC_TO_DEVICE, fl, len);
	}
	(void)renku_vn_winsys_bo_sync(renku->ws, &bo->rbo,
		VENUS_BLOB_SYNC_FROM_DEVICE, offset, size);
	mtx_unlock(&renku->lock);
}

/* -------------------------------------------------------------------------- */
/* Shmem Operations                                                           */
/* -------------------------------------------------------------------------- */

static void
renku_shmem_destroy_now(struct vn_renderer *renderer,
	struct vn_renderer_shmem *_shmem)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	struct renku_shmem *shmem = (struct renku_shmem *)_shmem;

	mtx_lock(&renku->lock);
	renku_vn_winsys_shmem_destroy(renku->ws, &shmem->rshmem);
	mtx_unlock(&renku->lock);

	free(shmem);
}

static void
renku_shmem_destroy(struct vn_renderer *renderer,
	struct vn_renderer_shmem *shmem)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	if (vn_renderer_shmem_cache_add(&renku->shmem_cache, shmem))
		return;
	renku_shmem_destroy_now(renderer, shmem);
}

static struct vn_renderer_shmem *
renku_shmem_create(struct vn_renderer *renderer, size_t size)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;

	struct vn_renderer_shmem *cached =
		vn_renderer_shmem_cache_get(&renku->shmem_cache, size);
	if (cached != NULL) {
		cached->refcount = VN_REFCOUNT_INIT(1);
		return cached;
	}

	struct renku_shmem *shmem = calloc(1, sizeof(*shmem));
	if (shmem == NULL)
		return NULL;

	mtx_lock(&renku->lock);
	int rc = renku_vn_winsys_shmem_create(renku->ws, size, &shmem->rshmem);
	if (rc == 0 && shmem->rshmem.mmap_ptr != NULL) {
		/*
		 * virgl_renderer_ctx_attach_resource() is asynchronous on the
		 * proxy socket to virgl_render_server. Emit and wait on a
		 * ring_idx=0 CPU timeline fence so the server is guaranteed to
		 * have mapped this shmem before vkr_ring references its res_id.
		 */
		uint64_t barrier_fence = 0;
		if (renku_vn_winsys_submit(renku->ws, NULL, 0, NULL, 0, 0,
				false, &barrier_fence) == 0 && barrier_fence != 0) {
			(void)renku_vn_winsys_wait_fence(renku->ws, barrier_fence, 5000);
		}
	}
	mtx_unlock(&renku->lock);

	if (rc != 0 || shmem->rshmem.mmap_ptr == NULL) {
		free(shmem);
		return NULL;
	}

	shmem->base.refcount = VN_REFCOUNT_INIT(1);
	shmem->base.res_id = renku_virgl_res_id(renku, shmem->rshmem.res_id);
	shmem->base.mmap_size = shmem->rshmem.mmap_size;
	shmem->base.mmap_ptr = shmem->rshmem.mmap_ptr;
	return &shmem->base;
}

/* -------------------------------------------------------------------------- */
/* Submit / Wait / Lifecycle                                                  */
/* -------------------------------------------------------------------------- */

static VkResult
renku_submit(struct vn_renderer *renderer,
	const struct vn_renderer_submit_batch *batch)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	mtx_lock(&renku->lock);
	VkResult res = renku_submit_batch_locked(renku, batch);
	mtx_unlock(&renku->lock);
	return res;
}

static VkResult
renku_wait(struct vn_renderer *renderer, const struct vn_renderer_wait *wait)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;
	const uint32_t timeout_ms = renku_timeout_ns_to_ms(wait->timeout);

	mtx_lock(&renku->lock);

	bool any_ready = false;
	for (uint32_t i = 0; i < wait->sync_count; i++) {
		struct renku_sync *sync = (struct renku_sync *)wait->syncs[i];
		const uint64_t target = wait->sync_values[i];
		if (sync == NULL || sync->value >= target) {
			any_ready = true;
			if (wait->wait_any)
				break;
			continue;
		}
		if (sync->pending_fence == 0) {
			if (!wait->wait_any) {
				mtx_unlock(&renku->lock);
				return VK_TIMEOUT;
			}
			continue;
		}

		int rc;
		do {
			rc = renku_vn_winsys_wait_fence(renku->ws, sync->pending_fence,
				timeout_ms);
		} while (rc == VENUS_ERR_TIMEDOUT && wait->timeout == UINT64_MAX);
		if (rc == 0) {
			if (sync->pending_value > sync->value)
				sync->value = sync->pending_value;
			sync->pending_fence = 0;
			if (sync->value >= target) {
				any_ready = true;
				if (wait->wait_any)
					break;
			}
		} else if (rc == VENUS_ERR_TIMEDOUT) {
			if (!wait->wait_any) {
				mtx_unlock(&renku->lock);
				return VK_TIMEOUT;
			}
		} else {
			mtx_unlock(&renku->lock);
			return VK_ERROR_DEVICE_LOST;
		}
	}

	if (wait->wait_any && wait->sync_count > 0 && !any_ready) {
		mtx_unlock(&renku->lock);
		return VK_TIMEOUT;
	}

	if (renku->gpu_synced_seq < renku->gpu_submit_seq)
		renku_sync_mapped_bos_locked(renku, false);
	mtx_unlock(&renku->lock);
	return VK_SUCCESS;
}

static void
renku_init_renderer_info(struct renku_renderer *renku)
{
	struct vn_renderer_info *info = &renku->base.info;
	const struct virgl_renderer_capset_venus *cap = &renku->capset;

	info->pci.vendor_id = RENKU_PCI_VENDOR_ID;
	info->pci.device_id = RENKU_PCI_DEVICE_ID;

	info->has_dma_buf_import = false;
	info->has_external_sync = false;
	info->has_timeline_sync = !VN_PERF(NO_TIMELINE_SYNC);
	info->has_implicit_fencing = false;
	info->has_guest_vram = false;

	info->wire_format_version = cap->wire_format_version;
	info->vk_xml_version = cap->vk_xml_version;
	info->vk_ext_command_serialization_spec_version =
		cap->vk_ext_command_serialization_spec_version;
	info->vk_mesa_venus_protocol_spec_version =
		cap->vk_mesa_venus_protocol_spec_version;

	STATIC_ASSERT(sizeof(info->vk_extension_mask) >=
		sizeof(cap->vk_extension_mask1));
	memcpy(info->vk_extension_mask, cap->vk_extension_mask1,
		sizeof(cap->vk_extension_mask1));

	info->max_timeline_count = RENKU_MAX_TIMELINE_COUNT;
}

static void
renku_destroy(struct vn_renderer *renderer,
	const VkAllocationCallbacks *alloc)
{
	struct renku_renderer *renku = (struct renku_renderer *)renderer;

	vn_renderer_shmem_cache_fini(&renku->shmem_cache);

	if (renku->ws != NULL) {
		if (renku->has_scratch_cs) {
			renku_vn_winsys_shmem_destroy(renku->ws, &renku->scratch_cs);
			renku->has_scratch_cs = false;
		}
		renku_vn_winsys_close(renku->ws);
		renku->ws = NULL;
	}

	mtx_destroy(&renku->lock);
	vk_free(alloc, renku);
}

static VkResult
renku_init(struct renku_renderer *renku)
{
	mtx_init(&renku->lock, mtx_plain);
	list_inithead(&renku->mapped_bos);

	const char *app_name = util_get_process_name();
	if (app_name == NULL || app_name[0] == '\0')
		app_name = "mesa-venus";

	if (renku_vn_winsys_open(NULL, app_name, &renku->ws) != 0 ||
	    renku->ws == NULL) {
		if (VN_DEBUG(INIT))
			vn_log(renku->instance, "renku: failed to open venus winsys");
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	if (!renku_vn_winsys_has_virgl_venus(renku->ws)) {
		if (VN_DEBUG(INIT))
			vn_log(renku->instance, "renku: guest lacks virglrenderer Venus");
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	size_t cap_size = 0;
	if (renku_vn_winsys_get_capset(renku->ws, 0, &renku->capset,
			sizeof(renku->capset), &cap_size) != 0 ||
	    cap_size < offsetof(struct virgl_renderer_capset_venus,
			vk_extension_mask1) + sizeof(renku->capset.vk_extension_mask1) ||
	    !renku->capset.supports_blob_id_0) {
		vn_log(renku->instance, "renku: invalid venus capset (size=%zu)",
			cap_size);
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	vn_renderer_shmem_cache_init(&renku->shmem_cache, &renku->base,
		renku_shmem_destroy_now);

	renku_init_renderer_info(renku);

	renku->base.ops.destroy = renku_destroy;
	renku->base.ops.submit = renku_submit;
	renku->base.ops.wait = renku_wait;

	renku->base.shmem_ops.create = renku_shmem_create;
	renku->base.shmem_ops.destroy = renku_shmem_destroy;

	renku->base.bo_ops.create_from_device_memory =
		renku_bo_create_from_device_memory;
	renku->base.bo_ops.create_from_dma_buf = NULL;
	renku->base.bo_ops.destroy = renku_bo_destroy;
	renku->base.bo_ops.export_dma_buf = renku_bo_export_dma_buf;
	renku->base.bo_ops.export_sync_file =
		vn_renderer_bo_export_sync_file_internal;
	renku->base.bo_ops.map = renku_bo_map;
	renku->base.bo_ops.flush = renku_bo_flush;
	renku->base.bo_ops.invalidate = renku_bo_invalidate;

	renku->base.sync_ops.create = renku_sync_create;
	renku->base.sync_ops.create_from_syncobj = NULL;
	renku->base.sync_ops.destroy = renku_sync_destroy;
	renku->base.sync_ops.export_syncobj = NULL;
	renku->base.sync_ops.reset = renku_sync_reset;
	renku->base.sync_ops.read = renku_sync_read;
	renku->base.sync_ops.write = renku_sync_write;

	return VK_SUCCESS;
}

VkResult
vn_renderer_create_renku(struct vn_instance *instance,
	const VkAllocationCallbacks *alloc, struct vn_renderer **renderer)
{
	struct renku_renderer *renku = vk_zalloc(alloc, sizeof(*renku),
		VN_DEFAULT_ALIGN, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
	if (renku == NULL)
		return VK_ERROR_OUT_OF_HOST_MEMORY;

	renku->instance = instance;

	VkResult res = renku_init(renku);
	if (res != VK_SUCCESS) {
		renku_destroy(&renku->base, alloc);
		return res;
	}

	*renderer = &renku->base;
	if (VN_DEBUG(INIT)) {
		vn_log(renku->instance,
			"renku backend initialized (device='%s', wire=%u, xml=0x%x)",
			renku->ws->vulkan_device_name,
			renku->capset.wire_format_version,
			renku->capset.vk_xml_version);
	}
	return VK_SUCCESS;
}
