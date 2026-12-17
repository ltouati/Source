/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _RENKU_VENUS_RING_H_
#define _RENKU_VENUS_RING_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
#include <atomic>
#define VENUS_ATOMIC(T) std::atomic<T>
#define venus_atomic_load_acq(p) \
	(p)->load(std::memory_order_acquire)
#define venus_atomic_load_rlx(p) \
	(p)->load(std::memory_order_relaxed)
#define venus_atomic_store_rel(p, v) \
	(p)->store((v), std::memory_order_release)
#define venus_atomic_store_seq(p, v) \
	(p)->store((v), std::memory_order_seq_cst)
#define venus_atomic_fence_seq() \
	std::atomic_thread_fence(std::memory_order_seq_cst)
#else
#include <stdatomic.h>
#define VENUS_ATOMIC(T) _Atomic T
#define venus_atomic_load_acq(p) \
	atomic_load_explicit((p), memory_order_acquire)
#define venus_atomic_load_rlx(p) \
	atomic_load_explicit((p), memory_order_relaxed)
#define venus_atomic_store_rel(p, v) \
	atomic_store_explicit((p), (v), memory_order_release)
#define venus_atomic_store_seq(p, v) \
	atomic_store_explicit((p), (v), memory_order_seq_cst)
#define venus_atomic_fence_seq() \
	atomic_thread_fence(memory_order_seq_cst)
#endif

#include "venus_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VENUS_CACHELINE_SIZE	64U
#define VENUS_PAGE_SIZE		4096U

/* -------------------------------------------------------------------------- */
/* Shared-Memory Control Page (4096 bytes at BAR2 offset 0)                   */
/* -------------------------------------------------------------------------- */

struct venus_shm_header {
	/* Cacheline 0: static layout metadata */
	uint32_t magic;			/* VENUS_SHM_MAGIC */
	uint32_t version;		/* VENUS_PROTOCOL_VERSION */
	uint64_t shm_size;		/* Total BAR2 shared memory size */
	uint32_t h2g_offset;		/* Byte offset of H2G ring buffer */
	uint32_t h2g_size;		/* Power-of-two capacity in bytes */
	uint32_t g2h_offset;		/* Byte offset of G2H ring buffer */
	uint32_t g2h_size;		/* Power-of-two capacity in bytes */
	uint64_t arena_offset;		/* Page-aligned data arena offset */
	uint64_t arena_size;		/* Data arena byte length */
	uint32_t features;		/* VENUS_FEAT_* */
	uint32_t epoch;			/* Incremented on reset */
	uint8_t _pad0[8];

	/* Cacheline 1: H2G producer state (written by host) */
	VENUS_ATOMIC(uint32_t) h2g_head;
	VENUS_ATOMIC(uint32_t) host_status;
	uint8_t _pad1[VENUS_CACHELINE_SIZE - 8];

	/* Cacheline 2: H2G consumer state (written by guest) */
	VENUS_ATOMIC(uint32_t) h2g_tail;
	VENUS_ATOMIC(uint32_t) guest_waiting;
	VENUS_ATOMIC(uint32_t) guest_status;
	uint8_t _pad2[VENUS_CACHELINE_SIZE - 12];

	/* Cacheline 3: G2H producer state (written by guest) */
	VENUS_ATOMIC(uint32_t) g2h_head;
	uint8_t _pad3[VENUS_CACHELINE_SIZE - 4];

	/* Cacheline 4: G2H consumer state (written by host) */
	VENUS_ATOMIC(uint32_t) g2h_tail;
	VENUS_ATOMIC(uint32_t) host_waiting;
	uint8_t _pad4[VENUS_CACHELINE_SIZE - 8];

	/* Cacheline 5: fast-path fence & telemetry counters */
	VENUS_ATOMIC(uint64_t) completed_fence;
	VENUS_ATOMIC(uint64_t) h2g_doorbells;
	VENUS_ATOMIC(uint64_t) g2h_doorbells;
	VENUS_ATOMIC(uint64_t) h2g_messages;
	VENUS_ATOMIC(uint64_t) g2h_messages;
	uint8_t _pad5[VENUS_CACHELINE_SIZE - 40];

	uint8_t _reserved[VENUS_SHM_HEADER_SIZE - (6 * VENUS_CACHELINE_SIZE)];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_shm_header) == VENUS_SHM_HEADER_SIZE,
	"venus_shm_header must be exactly 4096 bytes");

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

static inline bool
venus_is_power_of_two(uint32_t x)
{
	return x != 0 && (x & (x - 1U)) == 0;
}

static inline uint32_t
venus_align8(uint32_t n)
{
	return (n + 7U) & ~7U;
}

static inline uint64_t
venus_align_page(uint64_t n)
{
	return (n + (VENUS_PAGE_SIZE - 1ULL)) & ~((uint64_t)VENUS_PAGE_SIZE - 1ULL);
}

static inline int
venus_from_errno(int err)
{
	if (err == 0)
		return VENUS_OK;
	if (err == ENOMEM)
		return VENUS_ERR_NOMEM;
	if (err == EINVAL)
		return VENUS_ERR_INVALID;
	if (err == EAGAIN)
		return VENUS_ERR_AGAIN;
	if (err == EACCES)
		return VENUS_ERR_ACCES;
	if (err == EPERM)
		return VENUS_ERR_PERM;
	if (err == ENOENT)
		return VENUS_ERR_NOENT;
	if (err == EPIPE)
		return VENUS_ERR_PIPE;
	if (err == ENOSPC)
		return VENUS_ERR_NOSPC;
	if (err == ETIMEDOUT)
		return VENUS_ERR_TIMEDOUT;
	if (err == ENAMETOOLONG)
		return VENUS_ERR_NAMETOOLONG;
	if (err == ENOSYS)
		return VENUS_ERR_NOSYS;
	return VENUS_ERR_IO;
}

static inline uint32_t
venus_crc32(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xFFFFFFFFU;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= p[i];
		for (bit = 0; bit < 8; bit++) {
			uint32_t mask = -(crc & 1U);
			crc = (crc >> 1) ^ (0xEDB88320U & mask);
		}
	}
	return ~crc;
}

/* -------------------------------------------------------------------------- */
/* Shared-Memory Header Initialization & Validation                           */
/* -------------------------------------------------------------------------- */

static inline int
venus_shm_init(void *shm_base, uint64_t shm_size, uint32_t ring_size)
{
	struct venus_shm_header *hdr;
	uint64_t h2g_off, g2h_off, arena_off;

	if (shm_base == NULL)
		return VENUS_ERR_INVALID;
	if (ring_size == 0)
		ring_size = VENUS_DEFAULT_RING_SIZE;
	if (!venus_is_power_of_two(ring_size) || ring_size < VENUS_PAGE_SIZE)
		return VENUS_ERR_INVALID;

	h2g_off = VENUS_SHM_HEADER_SIZE;
	g2h_off = h2g_off + ring_size;
	arena_off = venus_align_page(g2h_off + ring_size);
	if (shm_size < arena_off + VENUS_PAGE_SIZE)
		return VENUS_ERR_NOSPC;

	memset(shm_base, 0, (size_t)arena_off);
	hdr = (struct venus_shm_header *)shm_base;
	hdr->magic = VENUS_SHM_MAGIC;
	hdr->version = VENUS_PROTOCOL_VERSION;
	hdr->shm_size = shm_size;
	hdr->h2g_offset = (uint32_t)h2g_off;
	hdr->h2g_size = ring_size;
	hdr->g2h_offset = (uint32_t)g2h_off;
	hdr->g2h_size = ring_size;
	hdr->arena_offset = arena_off;
	hdr->arena_size = shm_size - arena_off;
	hdr->features = VENUS_FEAT_BLOB_ZERO_COPY | VENUS_FEAT_TIMELINE_FENCE
		| VENUS_FEAT_PRESENT_BLIT;
	hdr->epoch = 1;

	venus_atomic_store_rel(&hdr->h2g_head, 0);
	venus_atomic_store_rel(&hdr->h2g_tail, 0);
	venus_atomic_store_rel(&hdr->g2h_head, 0);
	venus_atomic_store_rel(&hdr->g2h_tail, 0);
	venus_atomic_store_rel(&hdr->host_waiting, 0);
	venus_atomic_store_rel(&hdr->guest_waiting, 0);
	venus_atomic_store_rel(&hdr->completed_fence, 0);
	venus_atomic_store_rel(&hdr->host_status, VENUS_STATUS_HOST_READY);
	venus_atomic_store_rel(&hdr->guest_status, 0);

	return 0;
}

struct venus_shm_layout {
	uint64_t shm_size;
	uint32_t h2g_offset;
	uint32_t h2g_size;
	uint32_t g2h_offset;
	uint32_t g2h_size;
	uint64_t arena_offset;
	uint64_t arena_size;
};

/*
 * Validate shared-memory header from a single stack snapshot (prevents TOCTOU
 * against concurrent peer mutations) and optionally return the frozen layout.
 */
static inline int
venus_shm_validate_layout(const struct venus_shm_header *hdr,
	uint64_t mapped_size, struct venus_shm_layout *out_layout)
{
	struct {
		uint32_t magic;
		uint32_t version;
		uint64_t shm_size;
		uint32_t h2g_offset;
		uint32_t h2g_size;
		uint32_t g2h_offset;
		uint32_t g2h_size;
		uint64_t arena_offset;
		uint64_t arena_size;
	} snap;
	uint64_t h2g_end, g2h_end, arena_end;

	if (hdr == NULL || mapped_size < VENUS_SHM_HEADER_SIZE)
		return VENUS_ERR_INVALID;

	memcpy(&snap, (const void *)hdr, sizeof(snap));

	if (snap.magic != VENUS_SHM_MAGIC)
		return VENUS_ERR_PROTO;
	if (snap.version != VENUS_PROTOCOL_VERSION)
		return VENUS_ERR_PROTONOSUPPORT;
	if (snap.shm_size < VENUS_SHM_HEADER_SIZE || snap.shm_size > mapped_size)
		return VENUS_ERR_INVALID;
	if (!venus_is_power_of_two(snap.h2g_size) ||
	    !venus_is_power_of_two(snap.g2h_size))
		return VENUS_ERR_INVALID;
	if (snap.h2g_size < sizeof(struct venus_msg_header) * 4 ||
	    snap.g2h_size < sizeof(struct venus_msg_header) * 4 ||
	    snap.h2g_size > (1U << 30) || snap.g2h_size > (1U << 30))
		return VENUS_ERR_INVALID;
	if ((snap.h2g_offset & 7U) != 0 || (snap.g2h_offset & 7U) != 0)
		return VENUS_ERR_INVALID;
	if ((snap.arena_offset % VENUS_PAGE_SIZE) != 0 ||
	    (snap.arena_size % VENUS_PAGE_SIZE) != 0)
		return VENUS_ERR_INVALID;

	h2g_end = (uint64_t)snap.h2g_offset + snap.h2g_size;
	g2h_end = (uint64_t)snap.g2h_offset + snap.g2h_size;
	arena_end = snap.arena_offset + snap.arena_size;

	if (snap.h2g_offset < VENUS_SHM_HEADER_SIZE || h2g_end > snap.shm_size)
		return VENUS_ERR_INVALID;
	if (snap.g2h_offset < h2g_end || g2h_end > snap.shm_size)
		return VENUS_ERR_INVALID;
	if (snap.arena_offset < g2h_end || arena_end < snap.arena_offset ||
	    arena_end > snap.shm_size)
		return VENUS_ERR_INVALID;

	if (out_layout != NULL) {
		out_layout->shm_size = snap.shm_size;
		out_layout->h2g_offset = snap.h2g_offset;
		out_layout->h2g_size = snap.h2g_size;
		out_layout->g2h_offset = snap.g2h_offset;
		out_layout->g2h_size = snap.g2h_size;
		out_layout->arena_offset = snap.arena_offset;
		out_layout->arena_size = snap.arena_size;
	}
	return VENUS_OK;
}

static inline int
venus_shm_validate(const struct venus_shm_header *hdr, uint64_t mapped_size)
{
	return venus_shm_validate_layout(hdr, mapped_size, NULL);
}

/* -------------------------------------------------------------------------- */
/* Lock-Free SPSC Ring Buffer Operations                                      */
/* -------------------------------------------------------------------------- */

struct venus_ring_view {
	uint8_t *buf;
	uint32_t capacity;	/* Power of two */
	VENUS_ATOMIC(uint32_t) *head;
	VENUS_ATOMIC(uint32_t) *tail;
	VENUS_ATOMIC(uint32_t) *peer_waiting;
	VENUS_ATOMIC(uint32_t) *self_waiting;
};

static inline void
venus_ring_bind_h2g_layout(struct venus_shm_header *hdr,
	const struct venus_shm_layout *layout, bool is_host,
	struct venus_ring_view *ring)
{
	uint8_t *base = (uint8_t *)hdr;
	ring->buf = base + layout->h2g_offset;
	ring->capacity = layout->h2g_size;
	ring->head = &hdr->h2g_head;
	ring->tail = &hdr->h2g_tail;
	ring->peer_waiting = is_host ? &hdr->guest_waiting : &hdr->host_waiting;
	ring->self_waiting = is_host ? &hdr->host_waiting : &hdr->guest_waiting;
}

static inline void
venus_ring_bind_g2h_layout(struct venus_shm_header *hdr,
	const struct venus_shm_layout *layout, bool is_host,
	struct venus_ring_view *ring)
{
	uint8_t *base = (uint8_t *)hdr;
	ring->buf = base + layout->g2h_offset;
	ring->capacity = layout->g2h_size;
	ring->head = &hdr->g2h_head;
	ring->tail = &hdr->g2h_tail;
	ring->peer_waiting = is_host ? &hdr->guest_waiting : &hdr->host_waiting;
	ring->self_waiting = is_host ? &hdr->host_waiting : &hdr->guest_waiting;
}

static inline void
venus_ring_bind_h2g(struct venus_shm_header *hdr, bool is_host,
	struct venus_ring_view *ring)
{
	uint8_t *base = (uint8_t *)hdr;
	ring->buf = base + hdr->h2g_offset;
	ring->capacity = hdr->h2g_size;
	ring->head = &hdr->h2g_head;
	ring->tail = &hdr->h2g_tail;
	ring->peer_waiting = is_host ? &hdr->guest_waiting : &hdr->host_waiting;
	ring->self_waiting = is_host ? &hdr->host_waiting : &hdr->guest_waiting;
}

static inline void
venus_ring_bind_g2h(struct venus_shm_header *hdr, bool is_host,
	struct venus_ring_view *ring)
{
	uint8_t *base = (uint8_t *)hdr;
	ring->buf = base + hdr->g2h_offset;
	ring->capacity = hdr->g2h_size;
	ring->head = &hdr->g2h_head;
	ring->tail = &hdr->g2h_tail;
	ring->peer_waiting = is_host ? &hdr->guest_waiting : &hdr->host_waiting;
	ring->self_waiting = is_host ? &hdr->host_waiting : &hdr->guest_waiting;
}

static inline void
venus_ring_copy_in(uint8_t *buf, uint32_t cap, uint32_t pos,
	const void *src, uint32_t len)
{
	uint32_t mask = cap - 1U;
	uint32_t off = pos & mask;
	uint32_t first = cap - off;

	if (first >= len) {
		memcpy(buf + off, src, len);
	} else {
		memcpy(buf + off, src, first);
		memcpy(buf, (const uint8_t *)src + first, len - first);
	}
}

static inline void
venus_ring_copy_out(const uint8_t *buf, uint32_t cap, uint32_t pos,
	void *dst, uint32_t len)
{
	uint32_t mask = cap - 1U;
	uint32_t off = pos & mask;
	uint32_t first = cap - off;

	if (first >= len) {
		memcpy(dst, buf + off, len);
	} else {
		memcpy(dst, buf + off, first);
		memcpy((uint8_t *)dst + first, buf, len - first);
	}
}

static inline uint32_t
venus_ring_used(const struct venus_ring_view *ring)
{
	uint32_t head = venus_atomic_load_acq(ring->head);
	uint32_t tail = venus_atomic_load_acq(ring->tail);
	return head - tail;
}

static inline uint32_t
venus_ring_free(const struct venus_ring_view *ring)
{
	uint32_t used = venus_ring_used(ring);
	if (used >= ring->capacity)
		return 0;
	return ring->capacity - used;
}

/*
 * Push one framed message (header + optional payload + optional trailing data).
 * Sets *need_notify = true if peer is sleeping and needs a doorbell kick.
 * Returns 0 on success, -EAGAIN if ring is full, -EMSGSIZE if too large.
 */
static inline int
venus_ring_push_iov(struct venus_ring_view *ring,
	const struct venus_msg_header *msg,
	const void *payload, uint32_t payload_len,
	const void *extra, uint32_t extra_len,
	bool *need_notify)
{
	uint32_t total_payload = payload_len + extra_len;
	uint32_t raw_size;
	uint32_t framed_size;
	uint32_t head, tail, used;
	struct venus_msg_header hdr;

	if (total_payload < payload_len || total_payload > VENUS_MAX_MSG_PAYLOAD)
		return VENUS_ERR_MSGSIZE;

	raw_size = (uint32_t)sizeof(struct venus_msg_header) + total_payload;
	framed_size = venus_align8(raw_size);
	if (framed_size > ring->capacity)
		return VENUS_ERR_MSGSIZE;

	head = venus_atomic_load_rlx(ring->head);
	tail = venus_atomic_load_acq(ring->tail);
	used = head - tail;
	if (used > ring->capacity || (ring->capacity - used) < framed_size)
		return VENUS_ERR_AGAIN;

	hdr = *msg;
	hdr.magic = VENUS_MSG_MAGIC;
	hdr.payload_size = total_payload;

	venus_ring_copy_in(ring->buf, ring->capacity, head,
		&hdr, (uint32_t)sizeof(hdr));
	if (payload_len > 0 && payload != NULL) {
		venus_ring_copy_in(ring->buf, ring->capacity,
			head + (uint32_t)sizeof(hdr), payload, payload_len);
	}
	if (extra_len > 0 && extra != NULL) {
		venus_ring_copy_in(ring->buf, ring->capacity,
			head + (uint32_t)sizeof(hdr) + payload_len,
			extra, extra_len);
	}

	/* Publish new head, then fence before checking peer_waiting. */
	venus_atomic_store_rel(ring->head, head + framed_size);
	venus_atomic_fence_seq();

	if (need_notify != NULL)
		*need_notify = (venus_atomic_load_acq(ring->peer_waiting) != 0);

	return 0;
}

static inline int
venus_ring_push(struct venus_ring_view *ring,
	const struct venus_msg_header *msg,
	const void *payload, uint32_t payload_len,
	bool *need_notify)
{
	return venus_ring_push_iov(ring, msg, payload, payload_len, NULL, 0,
		need_notify);
}

/*
 * Pop one framed message from the ring.
 * Returns 0 on success, -EAGAIN if empty, -EPROTO if corrupted,
 * -ENOBUFS if payload exceeds dst_cap (does not consume the message).
 */
static inline int
venus_ring_pop(struct venus_ring_view *ring,
	struct venus_msg_header *msg_out,
	void *payload_dst, uint32_t dst_cap)
{
	uint32_t head, tail, avail;
	uint32_t raw_size, framed_size;
	struct venus_msg_header hdr;

	if (ring == NULL || msg_out == NULL || !venus_is_power_of_two(ring->capacity))
		return VENUS_ERR_INVALID;

	tail = venus_atomic_load_rlx(ring->tail);
	head = venus_atomic_load_acq(ring->head);
	avail = head - tail;

	if (avail == 0)
		return VENUS_ERR_AGAIN;
	if (avail > ring->capacity || avail < sizeof(struct venus_msg_header))
		return VENUS_ERR_PROTO;

	venus_ring_copy_out(ring->buf, ring->capacity, tail,
		&hdr, (uint32_t)sizeof(hdr));
	if (hdr.magic != VENUS_MSG_MAGIC)
		return VENUS_ERR_PROTO;
	if (hdr.payload_size > VENUS_MAX_MSG_PAYLOAD)
		return VENUS_ERR_PROTO;

	raw_size = (uint32_t)sizeof(struct venus_msg_header) + hdr.payload_size;
	framed_size = venus_align8(raw_size);
	if (framed_size > avail || framed_size > ring->capacity)
		return VENUS_ERR_PROTO;

	if (hdr.payload_size > dst_cap)
		return VENUS_ERR_NOBUFS;
	if (hdr.payload_size > 0 && payload_dst == NULL)
		return VENUS_ERR_INVALID;

	if (hdr.payload_size > 0 && payload_dst != NULL) {
		venus_ring_copy_out(ring->buf, ring->capacity,
			tail + (uint32_t)sizeof(hdr),
			payload_dst, hdr.payload_size);
	}

	*msg_out = hdr;
	venus_atomic_store_rel(ring->tail, tail + framed_size);
	return 0;
}

/* -------------------------------------------------------------------------- */
/* Shared-Memory Page-Aligned Arena Allocator (Coalescing Free List)          */
/* -------------------------------------------------------------------------- */

#define VENUS_ARENA_MAX_EXTENTS		256U

struct venus_arena_extent {
	uint64_t offset;
	uint64_t size;
};

struct venus_shm_arena {
	uint64_t base_offset;
	uint64_t total_size;
	uint32_t free_count;
	struct venus_arena_extent free_list[VENUS_ARENA_MAX_EXTENTS];
};

static inline int
venus_arena_init(struct venus_shm_arena *arena, uint64_t base_offset,
	uint64_t total_size)
{
	if (arena == NULL || total_size < VENUS_PAGE_SIZE)
		return VENUS_ERR_INVALID;
	if ((base_offset % VENUS_PAGE_SIZE) != 0 ||
	    (total_size % VENUS_PAGE_SIZE) != 0)
		return VENUS_ERR_INVALID;

	memset(arena, 0, sizeof(*arena));
	arena->base_offset = base_offset;
	arena->total_size = total_size;
	arena->free_count = 1;
	arena->free_list[0].offset = base_offset;
	arena->free_list[0].size = total_size;
	return 0;
}

static inline int
venus_arena_alloc(struct venus_shm_arena *arena, uint64_t size,
	uint64_t *offset_out)
{
	uint64_t aligned;
	uint32_t i;

	if (arena == NULL || offset_out == NULL || size == 0)
		return VENUS_ERR_INVALID;

	aligned = venus_align_page(size);
	if (aligned < size)
		return VENUS_ERR_OVERFLOW;

	for (i = 0; i < arena->free_count; i++) {
		if (arena->free_list[i].size >= aligned) {
			uint64_t off = arena->free_list[i].offset;
			if (arena->free_list[i].size == aligned) {
				memmove(&arena->free_list[i],
					&arena->free_list[i + 1],
					(arena->free_count - i - 1)
						* sizeof(arena->free_list[0]));
				arena->free_count--;
			} else {
				arena->free_list[i].offset += aligned;
				arena->free_list[i].size -= aligned;
			}
			*offset_out = off;
			return VENUS_OK;
		}
	}

	return VENUS_ERR_NOMEM;
}

static inline int
venus_arena_free(struct venus_shm_arena *arena, uint64_t offset, uint64_t size)
{
	uint64_t aligned;
	uint64_t end;
	uint32_t i;

	if (arena == NULL || size == 0 || (offset % VENUS_PAGE_SIZE) != 0)
		return VENUS_ERR_INVALID;

	aligned = venus_align_page(size);
	if (aligned < size)
		return VENUS_ERR_OVERFLOW;
	end = offset + aligned;
	if (end < offset || offset < arena->base_offset ||
	    end > arena->base_offset + arena->total_size)
		return VENUS_ERR_INVALID;

	/* Find sorted insertion position and reject overlaps / double frees. */
	for (i = 0; i < arena->free_count; i++) {
		uint64_t e_start = arena->free_list[i].offset;
		uint64_t e_end = e_start + arena->free_list[i].size;
		if (end <= e_start)
			break;
		if (offset < e_end)
			return VENUS_ERR_INVALID;	/* overlap / double free */
	}

	/* Try coalescing with previous extent. */
	bool merged_prev = false;
	if (i > 0) {
		struct venus_arena_extent *prev = &arena->free_list[i - 1];
		if (prev->offset + prev->size == offset) {
			prev->size += aligned;
			merged_prev = true;
		}
	}

	/* Try coalescing with next extent. */
	if (i < arena->free_count) {
		struct venus_arena_extent *next = &arena->free_list[i];
		if (merged_prev) {
			struct venus_arena_extent *prev = &arena->free_list[i - 1];
			if (prev->offset + prev->size == next->offset) {
				prev->size += next->size;
				memmove(&arena->free_list[i],
					&arena->free_list[i + 1],
					(arena->free_count - i - 1)
						* sizeof(arena->free_list[0]));
				arena->free_count--;
			}
			return VENUS_OK;
		}
		if (end == next->offset) {
			next->offset = offset;
			next->size += aligned;
			return VENUS_OK;
		}
	}

	if (merged_prev)
		return VENUS_OK;

	if (arena->free_count >= VENUS_ARENA_MAX_EXTENTS)
		return VENUS_ERR_NOSPC;

	memmove(&arena->free_list[i + 1], &arena->free_list[i],
		(arena->free_count - i) * sizeof(arena->free_list[0]));
	arena->free_list[i].offset = offset;
	arena->free_list[i].size = aligned;
	arena->free_count++;
	return 0;
}

static inline uint64_t
venus_arena_free_bytes(const struct venus_shm_arena *arena)
{
	uint64_t sum = 0;
	uint32_t i;

	if (arena == NULL)
		return 0;
	for (i = 0; i < arena->free_count; i++)
		sum += arena->free_list[i].size;
	return sum;
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_RING_H_ */
